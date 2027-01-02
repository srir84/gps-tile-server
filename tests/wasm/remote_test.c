/* remote_test.c: the browser reader (wasm/gpsw.c), compiled for this machine, reads datasets twice: once with all of their bytes,
 * and once like the page does it with datasets on a server (step 45, remote_host.h). Both get the same random questions and must
 * give the same answers, whatever is delivered when.
 *
 *   remote_test [--questions N] [--seed S] [--side X.gpri] [--plain] [--start] [--damage] [--lasting] [--steady] DATA.gpt2|DATA.gpsm ...
 *   The sidecar of DATA is DATA.gpri, or the one that --side says. Several datasets are open at once, and asked by turns.
 *   Sets of zones (FILE.gpt2.SET.gpzt beside each file with points) are asked, too: the sidecar has to list the same ones.
 *   --plain: without the sidecar. --start: only with what it says at its start, not with its pages. --damage: some pieces come with a wrong byte; the reader has to say which, and nothing else.
 *   --lasting: what lies on the server is wrong itself. The reader may give no answer then, but never another one.
 *   --steady: every question starts with nothing, and all it asks for comes at once: what a page's first visitor waits for. */
#define _POSIX_C_SOURCE 200809L

#include <fcntl.h>
#include <glob.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "remote_host.h"

static int add_file(const char *path, int remote)
{
    struct stat st;
    const int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size == 0)
        die("%s: can't be opened", path);
    const unsigned char *data = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (data == MAP_FAILED)
        die("%s: can't be mapped", path);
    return add_bytes(data, (uint64_t)st.st_size, remote);
}

struct local { /* the dataset with all of its bytes */
    int whole, parts, files[MAX_FILES / 2]; /* parts: 0 for a .gpt2 */
    uint64_t sizes[MAX_FILES / 2];
    char *paths[MAX_FILES / 2]; /* of the files with points, and of a rollup */
};

static struct gpsw_ds *open_here(const struct local *l)
{
    const struct host_file *f = &files[l->whole];
    struct gpsw_ds *ds = l->parts > 0 ? gpsw_open_manifest(f->data, (uint32_t)f->size, l->files, l->sizes, (uint32_t)l->parts, "x")
                                      : gpsw_open(l->whole, f->size, "x", 0);
    if (ds == NULL)
        die("a file that is here doesn't open: %s", gpsw_last_error());
    return ds;
}

/* The sets of zones that have a table beside each of the files with points. */
static void find_zones(struct data *d, const struct local *l)
{
    char name[4096];
    glob_t found;
    const uint32_t parts = gpsw_zone_files(d->here);
    const size_t n = strlen(l->paths[0]);
    snprintf(name, sizeof name, "%s.*.gpzt", l->paths[0]);
    if (parts == 0u || glob(name, 0, NULL, &found) != 0)
        return;
    for (size_t i = 0u; i < found.gl_pathc; i++) {
        struct zones *z = &d->zones[d->sets];
        uint32_t have = 0u;
        snprintf(z->name, sizeof z->name, "%.*s", (int)(strlen(found.gl_pathv[i]) - n - 6u), found.gl_pathv[i] + n + 1u);
        for (; have < parts; have++) {
            snprintf(name, sizeof name, "%s.%s.gpzt", l->paths[have], z->name);
            if (access(name, R_OK) != 0)
                break;
            z->here[have] = add_file(name, 0);
            z->there[have] = add_file(name, 1);
            z->sizes[have] = files[z->here[have]].size;
            if (gpsw_zone_file(d->here, z->here[have], z->sizes[have]) != (int)have)
                die("%s: the reader doesn't know which file this table belongs to", name);
        }
        if (have == parts && ++d->sets == MAX_SETS)
            break;
    }
    globfree(&found);
}

static void open_data(struct data *d, struct local *l, const char *path, int plain, int no_pages, const char *side)
{
    const size_t n = strlen(path);
    const int whole = l->whole = add_file(path, 0);
    char name[4096];
    d->side = -1;
    d->no_pages = no_pages;
    if (!plain) {
        snprintf(name, sizeof name, "%s.gpri", path);
        d->side = add_file(side != NULL ? side : name, 1);
        files[d->side].is_side = 1;
    }
    d->head = files[whole].data;
    d->head_len = 512u;
    d->size = files[whole].size;
    if (n > 5u && strcmp(path + n - 5u, ".gpsm") == 0) {
        const unsigned char *man = files[whole].data;
        const uint32_t man_len = d->head_len = (uint32_t)files[whole].size;
        if (gpsw_manifest_filenames(man, man_len) != 0)
            die("%s", gpsw_last_error());
        const char *slash = strrchr(path, '/');
        const int dir = slash != NULL ? (int)(slash - path) + 1 : 0;
        char *names = strdup((const char *)gpsw_out_ptr());
        for (char *at = strtok(names, "[],\""); at != NULL; at = strtok(NULL, "[],\"")) {
            snprintf(name, sizeof name, "%.*s%s", dir, path, at);
            l->files[l->parts] = add_file(name, 0);
            l->sizes[l->parts] = files[l->files[l->parts]].size;
            l->parts++;
            l->paths[d->parts] = strdup(name);
            d->handles[d->parts++] = add_file(name, 1);
        }
        free(names);
    } else {
        l->paths[0] = strdup(path);
        d->handles[d->parts++] = add_file(path, 1);
    }
    d->here = open_here(l);
    if (!plain) { /* without a sidecar nobody knows of them */
        find_zones(d, l);
        const char *why = open_zones(d, d->here);
        if (why == NULL)
            why = open_zones(d, d->here); /* once more, in the place of the first ones */
        if (why != NULL)
            die("zones that are here don't open: %s", why);
    }
    describe(d, d->here);
    find_names(d);
    /* Some places from everywhere, more from dense ones. */
    char spots[64][200];
    int spot_count = 0;
    for (int i = 0; i < 5; i++) { /* all of the box, then its quarters */
        const double w = (d->box[2] - d->box[0]) / 2, h = (d->box[3] - d->box[1]) / 2;
        const double x0 = d->box[0] + (i > 0 ? w * ((i - 1) % 2) : 0), y0 = d->box[1] + (i > 0 ? h * ((i - 1) / 2) : 0);
        snprintf(spots[spot_count], sizeof spots[0], "%.9f,%.9f,%.9f,%.9f", x0, y0, i == 0 ? d->box[2] : x0 + w, i == 0 ? d->box[3] : y0 + h);
        char target[300];
        snprintf(target, sizeof target, "/api/datasets/x/hotspots?bbox=%s&k=8", spots[spot_count++]);
        if (!ask_here(d, target))
            continue;
        char *const text = answer_text();
        for (const char *p = text; spot_count < 60 && (p = strstr(p, "\"bbox\":[")) != NULL; p++)
            snprintf(spots[spot_count++], sizeof spots[0], "%.*s", (int)strcspn(p + 8, "]"), p + 8);
        free(text);
    }
    for (int i = 0; i < spot_count; i++)
        add_places(d, spots[i], (i + 1) * PLACES / spot_count, 1000u);
}

static void must_open_there(struct data *d)
{
    const char *why = open_there(d);
    if (why != NULL)
        die("doesn't open: %s", why);
}

/* The page doesn't do that. With one byte less than the reader wants, or one file less than the .gpsm has, it says no. */
static void must_need_all_of_it(const struct data *d)
{
    const uint32_t without = d->side < 0 ? 0u : d->start - 1u;
    begin();
    if ((d->side >= 0 && open_with(d, without, d->parts) != NULL) || (d->parts > 1u && open_with(d, d->start, d->parts - 1u) != NULL))
        die("it opens although something is missing");
}

/* What the reader says of the tables on the server, of which its sidecar says something else. */
static const char *refusal(struct data *d)
{
    for (int i = 0; i < d->sets; i++) {
        struct zones *z = &d->zones[i];
        for (int round = 0; round < 1000; round++) {
            begin();
            const int rc = gpsw_zone_open(d->there, z->name, z->there, NULL);
            if (gpsw_remote_missing() != 0u || gpsw_remote_damaged())
                deliver();
            else if (rc != 0)
                return gpsw_last_error();
            else
                break;
        }
    }
    return "nothing";
}

static void must_describe_itself_alike(struct data *d)
{
    begin();
    if (gpsw_info_json(d->here) != 0)
        die("%s", gpsw_last_error());
    char *const info = answer_text();
    if (gpsw_info_json(d->there) != 0 || gpsw_remote_missing() != 0u)
        die("%s", gpsw_last_error());
    char *const other = answer_text();
    const int tracks = leave_out_tracks(info);
    if (strcmp(info, other) != 0)
        die("the dataset describes itself differently:\n%s\n%s", info, other);
    free(info);
    free(other);
    if (tracks) {
        d->tracks = 1;
        if (gpsw_ask(d->there, "GET", "/api/datasets/x/export.csv?order=track", "", "https", "maps.example") != 400 || gpsw_remote_missing() != 0u ||
            strstr(gpsw_last_error(), "order: the points have no tracks") == NULL)
            die("tracks of a file on a server: %s", gpsw_last_error());
    }
    if (!ask_here(d, "/api/datasets/x/zonal"))
        die("%s", gpsw_last_error());
    char *const sets = answer_text();
    const int status = gpsw_ask(d->there, "GET", "/api/datasets/x/zonal", "", "https", "maps.example");
    char *const others = answer_text(); /* refusal() writes another answer there */
    if (status != 200 || gpsw_remote_missing() != 0u || strcmp(sets, others) != 0)
        die("the dataset has other zones:\n%s\n%s\nthe reader says of them: %s", sets, others, refusal(d));
    free(sets);
    free(others);
}

/* The client has the last answer already: then it has to be told so, and only so. */
static void must_know_it_again(const char *name, struct data *d, struct question q, const struct answer *had)
{
    const char *const tag = strstr(had->head, "ETag: ");
    struct answer here, there = {.bytes = NULL};
    uint64_t rounds;
    snprintf(q.tags, sizeof q.tags, "%.*s", tag != NULL ? (int)strcspn(tag + 6, "\r") : 1, tag != NULL ? tag + 6 : "*"); /* an export has none */
    take_answer(&here, &q, ask(d, d->here, &q));
    if (here.status != 304)
        die("%s: %s: %d for a client that has %s", name, q.target, here.status, q.tags);
    if (ask_there(d, &q, &there, &rounds) == ANSWERED)
        must_be_the_same(name, &q, &here, &there);
    free(here.bytes);
    free(there.bytes);
}

int main(int argc, char **argv)
{
    static struct data data[4];
    static struct local local[4];
    static struct question last[4];
    const char *side = NULL;
    uint64_t n = 1000u;
    int plain = 0, no_pages = 0, at = 1;
    for (; at < argc && strncmp(argv[at], "--", 2) == 0; at++) {
        if (strcmp(argv[at], "--plain") == 0)
            plain = 1;
        else if (strcmp(argv[at], "--start") == 0)
            no_pages = 1;
        else if (strcmp(argv[at], "--damage") == 0)
            damage = 1;
        else if (strcmp(argv[at], "--lasting") == 0)
            lasting = 1;
        else if (strcmp(argv[at], "--steady") == 0)
            steady = 1;
        else if (strcmp(argv[at], "--side") == 0 && at + 1 < argc)
            side = argv[++at];
        else if (strcmp(argv[at], "--questions") == 0 && at + 1 < argc)
            n = strtoull(argv[++at], NULL, 10);
        else if (strcmp(argv[at], "--seed") == 0 && at + 1 < argc)
            rng_state = strtoull(argv[++at], NULL, 10) * UINT64_C(1000003);
        else
            die("unknown option %s", argv[at]);
    }
    const int count = argc - at;
    if (count < 1 || count > 4)
        die("usage: remote_test [--questions N] [--seed S] [--side X.gpri] [--plain] [--start] [--damage] [--lasting] [--steady] DATA...");
    for (int i = 0; i < count; i++) {
        open_data(&data[i], &local[i], argv[at + i], plain, no_pages, side);
        must_open_there(&data[i]);
        must_describe_itself_alike(&data[i]);
        must_need_all_of_it(&data[i]);
    }

    uint64_t questions = 0u, most_waves = 0u, refused = 0u, empty = 0u, zonal = 0u, zonal_waves = 0u, values = 0u, values_waves = 0u, outcomes[3] = {0u, 0u, 0u};
    for (; questions < n; questions++) {
        const int turn = count > 1 ? (int)below((uint64_t)count) : 0;
        struct data *const d = &data[turn];
        tracks_left_out = d->tracks;
        struct question q = last[turn];
        struct answer want, got = {.bytes = NULL};
        do
            next_question(d, &q);
        while (questions % 10u == 1u && d->sets > 0 && q.kind != ZONAL); /* there are always some about zones */
        last[turn] = q;
        take_answer(&want, &q, ask(d, d->here, &q));
        enum outcome how;
        do { /* one that was given up is asked again, after one about the file that is here, opened anew */
            uint64_t rounds;
            how = ask_there(d, &q, &got, &rounds);
            outcomes[how]++;
            most_waves = rounds > most_waves ? rounds : most_waves;
            zonal_waves = q.kind == ZONAL && rounds > zonal_waves ? rounds : zonal_waves;
            values_waves = (q.kind == VALUES || q.where[0] != '\0') && rounds > values_waves ? rounds : values_waves;
            if (how == GIVEN_UP) {
                struct gpsw_ds *const anew = open_here(&local[turn]);
                gpsw_close(d->here);
                d->here = anew;
                (void)open_zones(d, anew);
                take_answer(&got, &q, ask(d, d->here, &q));
                if (!same_answer(&want, &got))
                    die("%s: another answer after a question that was given up", q.target);
                free(got.bytes);
                got.bytes = NULL;
            }
        } while (how == GIVEN_UP);
        if (how == ANSWERED)
            must_be_the_same(argv[at + turn], &q, &want, &got);
        if (how == ANSWERED && want.status == 200 && below(16u) == 0u)
            must_know_it_again(argv[at + turn], d, q, &want);
        refused += want.status != 200;
        empty += strstr(want.head, "Points: 0\r") != NULL;
        zonal += want.status == 200 && q.kind == ZONAL;
        values += want.status == 200 && (q.kind == VALUES || q.where[0] != '\0' || q.of[0] != '\0');
        free(want.bytes);
        free(got.bytes);
        if (steady || below(4u) == 0u) { /* start from nothing again; sometimes the reader keeps what it knows of the index */
            forget();
            for (int i = 0; i < count; i++)
                if (steady || below(2u) == 0u)
                    must_open_there(&data[i]);
        }
    }
    printf("%" PRIu64 " questions: same answers here and there (%" PRIu64 " empty, %" PRIu64 " refused, %" PRIu64
           " given up), %.2f waves each, %" PRIu64 " at most, %d for opening, %.1f KB each",
           questions, empty, refused, outcomes[GIVEN_UP], (double)waves / (double)n, most_waves, opening, (double)delivered / 1e3 / (double)n);
    if (damage || lasting)
        printf(", %" PRIu64 " wrong pieces found, %" PRIu64 " of them in the data, %" PRIu64 " questions without an answer", wrong_total, wrong_in_data,
               outcomes[SPOILED]);
    if (zonal != 0u)
        printf(", %" PRIu64 " answers about zones after %" PRIu64 " at most", zonal, zonal_waves);
    if (values != 0u)
        printf(", %" PRIu64 " answers about values after %" PRIu64 " at most", values, values_waves);
    puts("");
    for (int i = 0; i < count; i++) {
        gpsw_close(data[i].here);
        gpsw_close(data[i].there);
    }
    return 0;
}
