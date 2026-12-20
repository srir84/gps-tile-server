/* demo.c: synthetic timed global flight generator (shared geometry with tools/demo_gen.c) writing
 * timed .pts binary records directly for zero-dependency `gpstiles demo`. Synthetic data only. */
#include "demo.h"

#include <math.h>
#include <string.h>

#include "geo.h"
#include "import.h"
#include "sys.h"

#define DEMO_EPOCH INT64_C(1704067200) /* 2024-01-01T00:00:00Z */
#define DEMO_SPAN_SEC 86400u           /* 24 hours */
#define DEMO_PI 3.14159265358979323846
#define DEMO_MAX_LAT 85.0
#define DEMO_BATCH_RECS 4096u

struct demo_hub {
    double lon;
    double lat;
};

struct demo_route {
    unsigned a;
    unsigned b;
    unsigned weight;
};

static const struct demo_hub HUBS[] = {
    {-73.7781, 40.6413},   {-118.4085, 33.9416}, {-87.9073, 41.9742}, {-122.3790, 37.6213},
    {-80.2870, 25.7959},   {-79.6248, 43.6777},  {-99.0721, 19.4361}, {-46.4731, -23.4356},
    {-58.5358, -34.8222},  {-0.4543, 51.4700},   {2.5479, 49.0097},   {8.5706, 50.0379},
    {4.7639, 52.3105},     {28.7519, 41.2753},   {55.3657, 25.2532},  {51.6081, 25.2731},
    {28.2460, -26.1392},   {31.4056, 30.1219},   {77.1025, 28.5562},  {72.8679, 19.0896},
    {103.9915, 1.3644},    {100.7501, 13.6900},  {113.9185, 22.3080}, {121.8052, 31.1443},
    {116.5975, 40.0799},   {139.7798, 35.5494},  {126.4407, 37.4602}, {151.1772, -33.9461},
};

static const struct demo_route ROUTES[] = {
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

struct demo_geom {
    double ax, ay, az;
    double bx, by, bz;
    double omega;
    double sin_omega;
    double mid_lon;
    unsigned cum_weight;
};

static uint64_t demo_rng(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * UINT64_C(0x2545F4914F6CDD1D);
}

static double demo_u01(uint64_t *state)
{
    return ((double)(demo_rng(state) >> 11) + 0.5) * (1.0 / 9007199254740992.0);
}

static double demo_approx_normal(uint64_t *state)
{
    return (demo_u01(state) + demo_u01(state) + demo_u01(state) - 1.5) * 2.0;
}

static void demo_lonlat_xyz(double lon_deg, double lat_deg, double *x, double *y, double *z)
{
    double lon = lon_deg * (DEMO_PI / 180.0);
    double lat = lat_deg * (DEMO_PI / 180.0);
    double clat = cos(lat);
    *x = clat * cos(lon);
    *y = clat * sin(lon);
    *z = sin(lat);
}

static uint32_t demo_diurnal_sec(uint64_t *rng, double mid_lon)
{
    for (;;) {
        uint32_t sec = (uint32_t)(demo_rng(rng) % DEMO_SPAN_SEC);
        double local_hr = fmod((double)sec / 3600.0 + mid_lon / 15.0 + 48.0, 24.0);
        double wave = 0.5 * (1.0 + cos((local_hr - 14.5) * (DEMO_PI / 12.0)));
        if (demo_u01(rng) < 0.14 + 0.86 * wave * wave)
            return sec;
    }
}

static void demo_put_le64(unsigned char *p, uint64_t v)
{
    for (unsigned i = 0; i < 8u; i++)
        p[i] = (unsigned char)(v >> (8u * i));
}

int demo_write_timed_pts(FILE *out, uint64_t count, uint64_t seed)
{
    if (out == NULL || count == 0u || count > DEMO_MAX_COUNT || seed == 0u)
        return -1;

    const size_t nroutes = sizeof ROUTES / sizeof ROUTES[0];
    struct demo_geom geom[sizeof ROUTES / sizeof ROUTES[0]];
    unsigned total_weight = 0;
    for (size_t i = 0; i < nroutes; i++) {
        demo_lonlat_xyz(HUBS[ROUTES[i].a].lon, HUBS[ROUTES[i].a].lat, &geom[i].ax, &geom[i].ay, &geom[i].az);
        demo_lonlat_xyz(HUBS[ROUTES[i].b].lon, HUBS[ROUTES[i].b].lat, &geom[i].bx, &geom[i].by, &geom[i].bz);
        double dot = geom[i].ax * geom[i].bx + geom[i].ay * geom[i].by + geom[i].az * geom[i].bz;
        if (dot > 1.0)
            dot = 1.0;
        else if (dot < -1.0)
            dot = -1.0;
        geom[i].omega = acos(dot);
        geom[i].sin_omega = sin(geom[i].omega);
        geom[i].mid_lon = atan2(geom[i].ay + geom[i].by, geom[i].ax + geom[i].bx) * (180.0 / DEMO_PI);
        total_weight += ROUTES[i].weight;
        geom[i].cum_weight = total_weight;
    }

    unsigned char hdr[IMPORT_TIMED_HEADER_SIZE];
    import_encode_timed_header(hdr, count);
    if (sys_fwrite(hdr, 1, sizeof hdr, out) != sizeof hdr)
        return -1;

    unsigned char batch[DEMO_BATCH_RECS * IMPORT_TIMED_RECORD_SIZE];
    size_t used = 0;
    uint64_t rng = seed;
    for (uint64_t i = 0; i < count; i++) {
        unsigned pick = (unsigned)(demo_rng(&rng) % total_weight);
        size_t r = 0;
        while (r + 1u < nroutes && pick >= geom[r].cum_weight)
            r++;
        const struct demo_geom *g = &geom[r];

        double u = demo_u01(&rng);
        double frac = ((demo_rng(&rng) & 7u) == 0u)
                          ? ((u < 0.5) ? demo_u01(&rng) * 0.06 : 1.0 - demo_u01(&rng) * 0.06)
                          : u;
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
        double spread = 0.08 + 0.35 * sin(frac * DEMO_PI);
        lon += demo_approx_normal(&rng) * spread;
        lat += demo_approx_normal(&rng) * (spread * 0.6);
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

        uint32_t sec = demo_diurnal_sec(&rng, g->mid_lon);
        int64_t ts = DEMO_EPOCH + (int64_t)sec;
        uint64_t code = geo_code(geo_world_x(lon), geo_world_y(lat));
        demo_put_le64(batch + used, code);
        demo_put_le64(batch + used + 8u, (uint64_t)ts);
        used += IMPORT_TIMED_RECORD_SIZE;
        if (used == sizeof batch) {
            if (sys_fwrite(batch, 1, used, out) != used)
                return -1;
            used = 0;
        }
    }
    if (used > 0u && sys_fwrite(batch, 1, used, out) != used)
        return -1;
    return 0;
}
