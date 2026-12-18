/* demo_gen.c: synthetic timed global flight generator for `make demo` (step 24), deterministic on a
 * given toolchain/libm. Emits CSV (lon,lat,time) along real great-circle hub corridors with a diurnal
 * local-daytime wave so scrubbing the Time Slider sweeps global traffic westward. Synthetic data only. */
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEMO_DEFAULT_COUNT 2000000u
#define DEMO_MAX_COUNT 20000000u
#define DEMO_EPOCH INT64_C(1704067200) /* 2024-01-01T00:00:00Z */
#define DEMO_SPAN_SEC 86400u           /* 24 hours */
#define DEMO_PI 3.14159265358979323846
#define DEMO_MAX_LAT 85.0

struct hub {
    double lon;
    double lat;
};

struct route_def {
    unsigned a;
    unsigned b;
    unsigned weight;
};

/* 28 major global aviation hubs across all inhabited continents. */
static const struct hub HUBS[] = {
    {-73.7781, 40.6413},   /* 0  JFK */
    {-118.4085, 33.9416},  /* 1  LAX */
    {-87.9073, 41.9742},   /* 2  ORD */
    {-122.3790, 37.6213},  /* 3  SFO */
    {-80.2870, 25.7959},   /* 4  MIA */
    {-79.6248, 43.6777},   /* 5  YYZ */
    {-99.0721, 19.4361},   /* 6  MEX */
    {-46.4731, -23.4356},  /* 7  GRU */
    {-58.5358, -34.8222},  /* 8  EZE */
    {-0.4543, 51.4700},    /* 9  LHR */
    {2.5479, 49.0097},     /* 10 CDG */
    {8.5706, 50.0379},     /* 11 FRA */
    {4.7639, 52.3105},     /* 12 AMS */
    {28.7519, 41.2753},    /* 13 IST */
    {55.3657, 25.2532},    /* 14 DXB */
    {51.6081, 25.2731},    /* 15 DOH */
    {28.2460, -26.1392},   /* 16 JNB */
    {31.4056, 30.1219},    /* 17 CAI */
    {77.1025, 28.5562},    /* 18 DEL */
    {72.8679, 19.0896},    /* 19 BOM */
    {103.9915, 1.3644},    /* 20 SIN */
    {100.7501, 13.6900},   /* 21 BKK */
    {113.9185, 22.3080},   /* 22 HKG */
    {121.8052, 31.1443},   /* 23 PVG */
    {116.5975, 40.0799},   /* 24 PEK */
    {139.7798, 35.5494},   /* 25 HND */
    {126.4407, 37.4602},   /* 26 ICN */
    {151.1772, -33.9461},  /* 27 SYD */
};

/* 56 high-traffic great-circle corridors spanning Americas, Transatlantic, EMEA, Asia-Pacific, and South. */
static const struct route_def ROUTES[] = {
    {0, 1, 5},   {0, 2, 5},   {0, 4, 4},   {0, 5, 3},   {1, 2, 4},   {1, 3, 5},
    {2, 3, 4},   {2, 4, 3},   {4, 6, 3},   {4, 7, 3},   {6, 1, 3},   {7, 8, 4},
    {0, 9, 6},   {0, 10, 5},  {0, 11, 4},  {2, 9, 4},   {5, 9, 3},   {1, 9, 3},
    {4, 10, 3},  {7, 10, 3},  {9, 10, 5},  {9, 11, 5},  {9, 12, 5},  {10, 11, 4},
    {10, 13, 4}, {11, 13, 5}, {12, 13, 3}, {9, 14, 5},  {10, 14, 4}, {11, 14, 4},
    {13, 14, 5}, {13, 17, 3}, {14, 15, 4}, {14, 16, 3}, {14, 18, 5}, {14, 19, 5},
    {15, 18, 3}, {17, 16, 3}, {18, 19, 5}, {18, 20, 4}, {19, 20, 4}, {20, 21, 5},
    {20, 22, 5}, {20, 27, 4}, {21, 22, 4}, {22, 23, 5}, {22, 25, 5}, {23, 24, 5},
    {23, 25, 5}, {24, 26, 4}, {25, 26, 5}, {25, 27, 3}, {25, 3, 4},  {25, 1, 4},
    {26, 1, 3},  {22, 1, 3},
};

struct route_geom {
    double ax, ay, az;
    double bx, by, bz;
    double omega;
    double sin_omega;
    double mid_lon;
    unsigned cum_weight;
};

static uint64_t rng_next(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * UINT64_C(0x2545F4914F6CDD1D);
}

/* Uniform double in (0, 1). */
static double rng_u01(uint64_t *state)
{
    return ((double)(rng_next(state) >> 11) + 0.5) * (1.0 / 9007199254740992.0);
}

/* Fast approximate zero-mean unit-variance normal via sum of 3 sequenced uniforms (Irwin-Hall, std = 0.5 -> *2). */
static double rng_approx_normal(uint64_t *state)
{
    double u1 = rng_u01(state);
    double u2 = rng_u01(state);
    double u3 = rng_u01(state);
    return (u1 + u2 + u3 - 1.5) * 2.0;
}

static void lonlat_to_xyz(double lon_deg, double lat_deg, double *x, double *y, double *z)
{
    double lon = lon_deg * (DEMO_PI / 180.0);
    double lat = lat_deg * (DEMO_PI / 180.0);
    double clat = cos(lat);
    *x = clat * cos(lon);
    *y = clat * sin(lon);
    *z = sin(lat);
}

static int parse_u64_strict(const char *s, uint64_t *out)
{
    if (s == NULL || *s == '\0')
        return -1;
    uint64_t v = 0;
    for (size_t i = 0; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        uint64_t d = (uint64_t)(s[i] - '0');
        if (v > (UINT64_MAX - d) / 10u)
            return -1;
        v = v * 10u + d;
    }
    *out = v;
    return 0;
}

/* Rejection-samples a UTC second in [0, 86400) weighted toward local solar daytime at mid_lon. */
static uint32_t sample_diurnal_sec(uint64_t *rng, double mid_lon)
{
    for (;;) {
        uint32_t sec = (uint32_t)(rng_next(rng) % DEMO_SPAN_SEC);
        double utc_hr = (double)sec / 3600.0;
        double local_hr = fmod(utc_hr + mid_lon / 15.0 + 48.0, 24.0);
        /* Peak around 14:30 local solar time, trough around 02:30 (6:1 day/night contrast). */
        double wave = 0.5 * (1.0 + cos((local_hr - 14.5) * (DEMO_PI / 12.0)));
        double prob = 0.14 + 0.86 * wave * wave;
        if (rng_u01(rng) < prob)
            return sec;
    }
}

int main(int argc, char **argv)
{
    uint64_t count = DEMO_DEFAULT_COUNT;
    uint64_t seed = UINT64_C(20240101);
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--count") == 0 && i + 1 < argc) {
            if (parse_u64_strict(argv[++i], &count) != 0 || count == 0u || count > DEMO_MAX_COUNT) {
                fprintf(stderr, "demo_gen: --count must be 1..%u\n", DEMO_MAX_COUNT);
                return 2;
            }
        } else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            if (parse_u64_strict(argv[++i], &seed) != 0 || seed == 0u) {
                fprintf(stderr, "demo_gen: --seed must be a positive integer\n");
                return 2;
            }
        } else {
            fprintf(stderr, "usage: demo-gen [--count N] [--seed S]\n");
            return 2;
        }
    }

    const size_t nroutes = sizeof ROUTES / sizeof ROUTES[0];
    struct route_geom geom[sizeof ROUTES / sizeof ROUTES[0]];
    unsigned total_weight = 0;
    for (size_t i = 0; i < nroutes; i++) {
        const struct hub *ha = &HUBS[ROUTES[i].a];
        const struct hub *hb = &HUBS[ROUTES[i].b];
        lonlat_to_xyz(ha->lon, ha->lat, &geom[i].ax, &geom[i].ay, &geom[i].az);
        lonlat_to_xyz(hb->lon, hb->lat, &geom[i].bx, &geom[i].by, &geom[i].bz);
        double dot = geom[i].ax * geom[i].bx + geom[i].ay * geom[i].by + geom[i].az * geom[i].bz;
        if (dot > 1.0)
            dot = 1.0;
        else if (dot < -1.0)
            dot = -1.0;
        geom[i].omega = acos(dot);
        geom[i].sin_omega = sin(geom[i].omega);
        double mx = geom[i].ax + geom[i].bx;
        double my = geom[i].ay + geom[i].by;
        geom[i].mid_lon = atan2(my, mx) * (180.0 / DEMO_PI);
        total_weight += ROUTES[i].weight;
        geom[i].cum_weight = total_weight;
    }

    static char outbuf[65536];
    setvbuf(stdout, outbuf, _IOFBF, sizeof outbuf);
    errno = 0;
    if (fputs("lon,lat,time\n", stdout) == EOF) {
        fprintf(stderr, "demo_gen: write failed: %s\n", strerror(errno != 0 ? errno : EIO));
        return 1;
    }

    uint64_t rng = seed;
    for (uint64_t i = 0; i < count; i++) {
        unsigned pick = (unsigned)(rng_next(&rng) % total_weight);
        size_t r = 0;
        while (r + 1u < nroutes && pick >= geom[r].cum_weight)
            r++;
        const struct route_geom *g = &geom[r];

        /* Concentrate slightly near endpoints (terminal approach/departure) while keeping smooth airways. */
        double u = rng_u01(&rng);
        double frac;
        if ((rng_next(&rng) & 7u) == 0u) {
            /* 12.5% near hub approach/departure rings */
            double d = rng_u01(&rng) * 0.06;
            frac = (u < 0.5) ? d : (1.0 - d);
        } else {
            frac = u;
        }

        double x, y, z;
        if (g->sin_omega < 1e-6) {
            x = g->ax;
            y = g->ay;
            z = g->az;
        } else {
            double wa = sin((1.0 - frac) * g->omega) / g->sin_omega;
            double wb = sin(frac * g->omega) / g->sin_omega;
            x = wa * g->ax + wb * g->bx;
            y = wa * g->ay + wb * g->by;
            z = wa * g->az + wb * g->bz;
        }
        double norm = sqrt(x * x + y * y + z * z);
        if (norm > 0.0) {
            x /= norm;
            y /= norm;
            z /= norm;
        }
        double lat = asin(z < -1.0 ? -1.0 : z > 1.0 ? 1.0 : z) * (180.0 / DEMO_PI);
        double lon = atan2(y, x) * (180.0 / DEMO_PI);

        /* Narrow lateral airway scatter (wider slightly mid-ocean, tight near hubs). */
        double spread = 0.08 + 0.35 * sin(frac * DEMO_PI);
        lon += rng_approx_normal(&rng) * spread;
        lat += rng_approx_normal(&rng) * (spread * 0.6);
        if (lon > 180.0)
            lon -= 360.0;
        else if (lon < -180.0)
            lon += 360.0;
        if (lat > DEMO_MAX_LAT)
            lat = DEMO_MAX_LAT;
        else if (lat < -DEMO_MAX_LAT)
            lat = -DEMO_MAX_LAT;
        if (fabs(lon) < 5e-6 && fabs(lat) < 5e-6)
            lon = 0.0001;

        uint32_t sec = sample_diurnal_sec(&rng, g->mid_lon);
        int64_t ts = DEMO_EPOCH + (int64_t)sec;
        errno = 0;
        if (printf("%.5f,%.5f,%lld\n", lon, lat, (long long)ts) < 0) {
            fprintf(stderr, "demo_gen: write failed: %s\n", strerror(errno != 0 ? errno : EIO));
            return 1;
        }
    }

    errno = 0;
    if (fflush(stdout) != 0 || ferror(stdout)) {
        fprintf(stderr, "demo_gen: write failed: %s\n", strerror(errno != 0 ? errno : EIO));
        return 1;
    }
    return 0;
}
