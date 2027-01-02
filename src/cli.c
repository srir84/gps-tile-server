/* cli.c: reads the options of all commands, and prints their messages (cli.h). */
#define _POSIX_C_SOURCE 200809L

#include "cli.h"

#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cache.h"
#include "demo.h"
#include "geo.h"
#include "server.h"
#include "sys.h"
#include "unpack.h"
#include "www.h"
#include "ztable.h"

const char *cli_command; /* run() in main.c says which. (A static that starts as something would take 16 KiB of the program's file on macOS.) */

void printable_copy(char *out, size_t size, const char *in)
{
    size_t n = 0u;
    for (; n + 1u < size && in[n] != '\0'; n++) {
        const unsigned char c = (unsigned char)in[n];
        out[n] = c < 0x20u || c == 0x7fu ? '?' : (char)c;
    }
    out[n] = '\0';
}

char *help_for(const char *command)
{
    static char *text; /* stays: what this returns lies in it */
    if (text == NULL)
        text = unpack(www_packed, www_packed_size, www_help_size);
    if (text == NULL)
        return NULL;
    const size_t length = strcspn(command, " "); /* `manifest add` is told with `manifest` */
    for (char *at = text; (at = strstr(at, "\n@ ")) != NULL; at++) { /* each command's help is behind a line "@ COMMAND" */
        if (strncmp(at + 3, command, length) == 0 && at[3u + length] == '\n') {
            char *help = at + 4 + length, *end = strstr(help, "\n@ ");
            if (end != NULL)
                end[1] = '\0'; /* one command's help is all that a run shows */
            return help;
        }
    }
    return NULL;
}

/* "usage: gpstiles COMMAND ...", the first line of its help. */
static const char *usage(void)
{
    char *help = help_for(cli_command);
    if (help == NULL)
        return "try 'gpstiles help'";
    help[strcspn(help, "\n")] = '\0';
    return help;
}

int say(int status, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fprintf(stderr, "gpstiles %s: ", cli_command);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    return status;
}

int bad_argument(const char *what, const char *arg, const char *want)
{
    char shown[33];
    printable_copy(shown, sizeof shown, arg);
    return say(2, "bad %s '%s' (%s)", what, shown, want != NULL ? want : usage());
}

int missing(const char *what)
{
    return say(2, "missing %s (%s)", what, usage());
}

int file_error(const char *path, const char *reason)
{
    const size_t size = strlen(path) + 1u;
    char *const shown = sys_malloc(size);
    if (shown != NULL)
        printable_copy(shown, size, path);
    say(1, "%s: %s", shown != NULL ? shown : "(out of memory)", reason);
    free(shown);
    return 1;
}

static const struct {
    uint8_t kind, least;
    uint32_t most, usual;
} option[OPTIONS] = {
#define X(name, text, kind, least, most, usual, want) {OPTION_##kind, least, most, usual},
    CLI_OPTIONS(X)
#undef X
};

/* Their names and what they want, one behind the other. */
static const char words[] =
#define X(name, text, kind, least, most, usual, want) text "\0" want "\0"
    CLI_OPTIONS(X)
#undef X
    ;

/* The option with this name, and what it wants; or OPTIONS. */
static unsigned find_option(const char *name, const char **want)
{
    const char *p = words;
    for (unsigned k = 0u; k < OPTIONS; k++) {
        const int found = strcmp(p, name) == 0;
        p += strlen(p) + 1u;
        *want = *p != '\0' ? p : *want;
        p += strlen(p) + 1u;
        if (found)
            return k;
    }
    return OPTIONS;
}

/* Reads the value s of option k. Returns 0, or -1: it is something else than it should be. */
static APART int read_value(struct options *o, unsigned k, const char *s)
{
    uint64_t *const number = &o->number[k], most = option[k].most != 0u ? option[k].most : UINT64_MAX;
    const size_t size = strlen(s), digits = strspn(s, "0123456789"), colon = strcspn(s, ":");
    size_t from = 0u;
    switch ((enum option_kind)option[k].kind) {
    case OPTION_FLAG:
    case OPTION_TEXT:
    case OPTION_MANY:
        return 0;
    case OPTION_NAME:
        return size != 0u ? 0 : -1;
    case OPTION_SIGNED:
        return text_to_whole(s, size, &o->whole[k]);
    case OPTION_HOST: {
        struct in_addr address;
        return inet_pton(AF_INET, s, &address) == 1 ? 0 : -1;
    }
    case OPTION_SIZE: { /* K, M and G are powers of 1024 */
        static const char units[] = "KMGkmg";
        const char *const unit = digits + 1u == size ? strchr(units, s[digits]) : NULL;
        if (unit == NULL || text_to_number(s, digits, UINT64_C(1) << 26, number) != 0)
            return -1;
        *number <<= 10u * ((unsigned)(unit - units) % 3u + 1u);
        return *number >= UINT64_C(1) << 20 && *number <= UINT64_C(64) << 30 ? 0 : -1;
    }
    case OPTION_COLUMN:
        if (digits != size) {
            *number = 0u;
            return s[0] != '-' && size <= 128u ? 0 : -1;
        }
        break;
    case OPTION_GRID:
        if (colon == size || text_to_whole(s, colon, &o->whole[k]) != 0)
            return -1;
        from = colon + 1u;
        break;
    case OPTION_NUMBER:
        break;
    }
    return text_to_number(s + from, size - from, most, number) == 0 && *number >= option[k].least ? 0 : -1;
}

int options_read(struct options *o, uint64_t may, uint64_t must, int least, int most, int argc, char **argv)
{
    /* Of two the last one counts, as scripts are used to that add their own behind the usual ones. But a question with two times or two boxes is a mistake, and so is
     * a second one of those that decide what the numbers in a file mean, or who may show the page. */
    const uint64_t once = most != FILES_BEHIND && most != 0 ? UINT64_MAX : OPT(RAW) | OPT(GRID) | OPT(SLOT) | OPT(FRAME_ORIGIN);
    int i = 0;
    memset(o, 0, sizeof *o);
    for (unsigned k = 0u; k < OPTIONS; k++)
        o->number[k] = (may >> k & 1u) != 0u ? option[k].usual : 0u;
    o->args = argv;
    for (; i < argc; i++) {
        char *const arg = argv[i];
        /* A place can begin with a -, too: `where` has only an option with two of them. */
        const int other = arg[0] != '-' || (o->n != 0 && arg[1] >= '0' && arg[1] <= '9') || (may == OPT(ZOOM) && arg[1] != '-');
        if (other && most == FILES_BEHIND)
            break;
        if (other && o->n < most) {
            argv[o->n++] = arg;
            continue;
        }
        const char *want = NULL;
        const unsigned k = other ? OPTIONS : find_option(arg, &want);
        const int flag = k < OPTIONS && option[k].kind == OPTION_FLAG;
        if (k == OPTIONS || (may >> k & 1u) == 0u || (!flag && ++i == argc))
            return bad_argument("argument", arg, NULL);
        char *const value = flag ? arg : argv[i];
        if (option[k].kind == OPTION_MANY ? o->many == OPTIONS_MANY : (once >> k & 1u) != 0u && o->text[k] != NULL)
            return bad_argument("argument", arg, option[k].kind == OPTION_MANY ? "given more than 16 times" : "given more than once");
        if (option[k].kind == OPTION_MANY) {
            o->each[o->many].option = (enum option)k;
            o->each[o->many++].value = value;
        }
        if (read_value(o, k, value) != 0)
            return bad_argument(arg, value, want);
        o->text[k] = value;
        o->given |= UINT64_C(1) << k;
    }
    if (most == FILES_BEHIND) {
        o->args = argv + i;
        o->n = argc - i;
        for (int f = 0; f < o->n; f++) {
            if (o->args[f][0] == '-')
                return bad_argument("argument", o->args[f], may != 0u ? "options go before the input files" : NULL);
        }
    }
    if (o->n < least || (o->given & must) != must)
        return missing("arguments");
    o->has_time = HAS(o, T0);
    if (HAS(o, T0) != HAS(o, T1))
        return say(2, "--t0 and --t1 must both be given");
    if (o->has_time && o->whole[OPT_T0] > o->whole[OPT_T1])
        return say(2, "--t0 must be <= --t1");
    return 0;
}
