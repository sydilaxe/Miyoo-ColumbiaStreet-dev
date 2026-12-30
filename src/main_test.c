/* Headless host harness: plays a scripted button sequence over the real
 * samples, writes a WAV of the audio and a screenshot of each page, then
 * checks the engine: straight break playback, bit depth, compressor,
 * pattern generation, save / load and DSP time.
 *
 * usage: cs_test OUTDIR [APP_DIR]   (APP_DIR holds breaks/ and bass/) */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "aclock.h"
#include "breaks.h"
#include "engine.h"
#include "gfx.h"
#include "link.h"
#include "midi.h"
#include "sync.h"
#include "ui.h"
#include "update.h"

#define RATE 48000

typedef struct {
    int ms, btn, down;
    const char *shot;
} Ev;

#define PRESS(t, b) {t, b, 1, NULL}, {t + 60, b, 0, NULL}
#define SHOT(t, name) {t, -1, 0, name}

static const Ev script[] = {
    PRESS(0, BTN_START),
    SHOT(3000, "pattern"),
    /* punch-in effects: repeat 1/16, reverse, tape stop */
    {4000, BTN_R2, 1, NULL},
    {4050, BTN_RIGHT, 1, NULL},
    SHOT(4600, "fx_repeat"),
    {5200, BTN_RIGHT, 0, NULL},
    {5300, BTN_LEFT, 1, NULL},
    {6300, BTN_LEFT, 0, NULL},
    {6400, BTN_DOWN, 1, NULL},
    {7600, BTN_DOWN, 0, NULL},
    {7650, BTN_R2, 0, NULL},
    /* L2 sweep */
    {8000, BTN_L2, 1, NULL},
    SHOT(9000, "filter"),
    {10000, BTN_L2, 0, NULL},
    /* pattern edits: BRK3 ALT cell, more hits, B+right rotates, B tap re-rolls */
    PRESS(10500, BTN_DOWN), PRESS(10600, BTN_DOWN), PRESS(10700, BTN_RIGHT), PRESS(10800, BTN_RIGHT),
    PRESS(10900, BTN_X),
    {11000, BTN_B, 1, NULL}, PRESS(11050, BTN_RIGHT), {11200, BTN_B, 0, NULL},
    SHOT(11400, "pattern_edit"),
    /* CHOP page: BRK2, bits down to 6, compressor up, filter */
    PRESS(12000, BTN_R1), PRESS(12100, BTN_RIGHT),
    PRESS(12200, BTN_UP), PRESS(12300, BTN_UP), PRESS(12400, BTN_UP), /* -> BITS */
    {12500, BTN_Y, 1, NULL}, {13600, BTN_Y, 0, NULL},
    PRESS(13700, BTN_DOWN), PRESS(13800, BTN_DOWN), /* -> COMP */
    {13900, BTN_X, 1, NULL}, {15200, BTN_X, 0, NULL},
    SHOT(16000, "chop"),
    /* BASS page: riff up */
    PRESS(16500, BTN_R1), PRESS(16600, BTN_DOWN), PRESS(16700, BTN_DOWN), PRESS(16800, BTN_DOWN),
    PRESS(16900, BTN_X),
    SHOT(18000, "bass"),
    /* MIX page: master glue up */
    PRESS(18500, BTN_R1), PRESS(18600, BTN_LEFT), PRESS(18700, BTN_DOWN),
    PRESS(18800, BTN_X), PRESS(18900, BTN_X),
    SHOT(20000, "mix"),
    /* SONG page: save to A, a new beat, save to B, queue A */
    PRESS(20500, BTN_R1), PRESS(20600, BTN_X),
    PRESS(21000, BTN_SELECT), PRESS(21100, BTN_RIGHT), PRESS(21200, BTN_X),
    PRESS(21400, BTN_LEFT), PRESS(21500, BTN_A),
    SHOT(21600, "song"),
    /* the generated beat on the pattern page */
    PRESS(22500, BTN_R1), PRESS(22600, BTN_DOWN), PRESS(22700, BTN_DOWN), PRESS(22800, BTN_X),
    SHOT(22900, "random"),
    PRESS(22950, BTN_X),
    PRESS(23050, BTN_R1),
    PRESS(23200, BTN_SELECT),
    SHOT(25000, "pattern_generated"),
    PRESS(29900, BTN_START),
};
#define NSCRIPT ((int)(sizeof script / sizeof script[0]))
#define TOTAL_MS 30000

static void put32(FILE *f, uint32_t v) { fwrite(&v, 4, 1, f); }
static void put16(FILE *f, uint16_t v) { fwrite(&v, 2, 1, f); }

static void write_wav(const char *path, const int16_t *pcm, int frames)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    fwrite("RIFF", 1, 4, f);
    put32(f, 36 + frames * 4);
    fwrite("WAVEfmt ", 1, 8, f);
    put32(f, 16);
    put16(f, 1);
    put16(f, 2);
    put32(f, RATE);
    put32(f, RATE * 4);
    put16(f, 4);
    put16(f, 16);
    fwrite("data", 1, 4, f);
    put32(f, frames * 4);
    fwrite(pcm, 4, frames, f);
    fclose(f);
}

static void write_ppm(const char *path, const uint32_t *fb)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    fprintf(f, "P6\n%d %d\n255\n", SCREEN_W, SCREEN_H);
    for (int i = 0; i < SCREEN_W * SCREEN_H; i++) {
        uint8_t px[3] = {(uint8_t)(fb[i] >> 16), (uint8_t)(fb[i] >> 8), (uint8_t)fb[i]};
        fwrite(px, 1, 3, f);
    }
    fclose(f);
}

static uint32_t fb[SCREEN_W * SCREEN_H];

/* silence every channel but v, with plain settings */
static void solo_channel(int v)
{
    for (int i = 0; i < NV; i++) {
        song.pat.mute[i] = i != v;
        song.solo[i] = 0;
        for (int r = 0; r < NROW; r++)
            song.pat.cell[i][r].on = 0;
    }
    song.send[v] = 0;
    song.pan[v] = 0;
    song.vol[v] = 100;
    song.master = 77; /* gain = 0.77^2 * 1.3 ~ 0.77 */
    song.master_drive = 0;
    song.glue = 0;
    song.verb_time = 0;
}

static double corr(const float *a, const float *b, int n)
{
    double ab = 0, aa = 1e-12, bb = 1e-12;
    for (int i = 0; i < n; i++) {
        ab += a[i] * b[i];
        aa += a[i] * a[i];
        bb += b[i] * b[i];
    }
    return ab / sqrt(aa * bb);
}

/* render n frames to a mono float buffer (left channel) */
static UpdateStatus fake_update; /* the update prompt, as if v9.9.9 were out */
static void fake_install(void)
{
    fake_update.state = UP_INSTALLING;
    fake_update.progress = 42;
}

static void render_mono(float *dst, int n)
{
    static int16_t buf[2048 * 2];
    for (int done = 0; done < n;) {
        int k = n - done < 1024 ? n - done : 1024;
        engine_render(buf, k);
        for (int i = 0; i < k; i++)
            dst[done + i] = buf[2 * i] / 32768.f;
        done += k;
    }
}

/* Wi-Fi sync over a simulated network: a leader 1.7 steps ahead whose
 * packets arrive 3 ms late at best and up to 40 ms later at random (one in
 * twenty held 100 ms, as for a power-saving unit), read only every 33 ms,
 * with the audio made in 1024-frame buffers. echo: the leader echoes our
 * packets (a current unit), or not (an older one). Returns how far the
 * follower is heard from the leader over the last 4 of 20 s, in ms. */
static unsigned sim_rand = 12345;
static double sim_jitter(void)
{
    sim_rand = sim_rand * 1103515245u + 12345u;
    double u = (sim_rand >> 8) / 16777216.0;
    return 3000.0 + (u < 0.05 ? 100000.0 : u * 40000.0);
}

typedef struct {
    uint8_t b[SYNC_PKT_LEN];
    uint64_t at;
    int live;
} SimPkt;

static void sim_sync(int echo, double *mean_ms, double *worst_ms, float *delay)
{
    const double bpm = 120.0, spu = bpm / 15e6; /* 16ths per us */
    const uint64_t off = 987654321ULL;           /* the leader's clock runs elsewhere */
    const int buf = 1024;
    song_default();
    engine_init(RATE);
    song.bpm = 97.f;
    song.sync_mode = SYNC_FOLLOW;
    sync_core_init(100);
    aclock_init(RATE, 0);
    static int16_t pcm[2 * 1024];
    SimPkt q[64];
    memset(q, 0, sizeof q);
    uint64_t heard_mine = 0, heard_mine_at = 0;
    double sum = 0, worst = 0;
    int n = 0;
    uint64_t next_cb = 0, next_poll = 0, next_lead = 7000, next_mine = 57000;
    for (uint64_t t = 0; t < 20000000ULL; t += 250) {
        double lead_pos = 1.7 + spu * (double)t, wire_pos = lead_pos + SYNC_WIRE_LEAD_US * spu;
        if (t >= next_cb) { /* the audio device asks for a buffer */
            aclock_request(t, buf);
            engine_render(pcm, buf);
            aclock_made(buf, engine_position(), engine_steps_per_frame());
            next_cb += (uint64_t)(buf * 1e6 / RATE);
        }
        if (t >= next_lead) { /* the leader sends */
            next_lead += 100000;
            for (int i = 0; i < 64; i++)
                if (!q[i].live) {
                    uint8_t *b = q[i].b;
                    uint64_t ts = t + off;
                    float fb = (float)bpm;
                    uint32_t id = 7;
                    memset(b, 0, sizeof q[i].b);
                    memcpy(b, "HI5S", 4);
                    b[4] = 1, b[5] = 1, b[6] = SYNC_LEAD;
                    memcpy(b + 8, &id, 4);
                    memcpy(b + 12, &fb, 4);
                    memcpy(b + 16, &wire_pos, 8);
                    memcpy(b + 24, &ts, 8);
                    if (echo && heard_mine_at && t - heard_mine_at < 1000000) {
                        uint32_t me = 100, hold = (uint32_t)(t - heard_mine_at);
                        b[7] = 1;
                        memcpy(b + 32, &me, 4);
                        memcpy(b + 36, &heard_mine, 8);
                        memcpy(b + 44, &hold, 4);
                    }
                    q[i].at = t + (uint64_t)sim_jitter();
                    q[i].live = 1;
                    break;
                }
        }
        if (t >= next_mine) { /* we send; the leader hears it a trip later */
            next_mine += 100000;
            uint8_t b[SYNC_PKT_LEN];
            sync_make_packet(b, t);
            memcpy(&heard_mine, b + 24, 8);
            heard_mine_at = t + (uint64_t)sim_jitter();
        }
        if (t >= next_poll) { /* the screen's frame reads what has come in */
            next_poll += 33000;
            for (int i = 0; i < 64; i++)
                if (q[i].live && q[i].at <= t) {
                    sync_handle_packet(q[i].b, SYNC_PKT_LEN, q[i].at);
                    q[i].live = 0;
                }
        }
        if (t >= 16000000ULL && t % 10000 == 0) {
            double mine;
            if (aclock_position(t, &mine)) {
                double e = fmod(lead_pos - mine, 16.0);
                if (e > 8)
                    e -= 16;
                if (e <= -8)
                    e += 16;
                e = fabs(e / spu / 1000.0);
                sum += e;
                worst = e > worst ? e : worst;
                n++;
            }
        }
    }
    *mean_ms = n ? sum / n : 1e9;
    *worst_ms = worst;
    *delay = sync_status()->delay_ms;
    engine_set_rate(1.0);
    sync_core_init(1);
}

int main(int argc, char **argv)
{
    const char *out = argc > 1 ? argv[1] : "build/test";
    const char *app = argc > 2 ? argv[2] : "dist/ColumbiaStreet";
    char path[512];

    engine_init(RATE);
    snprintf(path, sizeof path, "%s/breaks", app);
    int nb = breaks_load_dir(path);
    snprintf(path, sizeof path, "%s/bass", app);
    int ns = bass_load_dir(path);
    if (!nbanks)
        breaks_fallback();
    printf("samples: %d banks, %d bass\n", nb, ns);
    for (int i = 0; i < nbanks; i++)
        printf("bank %-6s %5.1f BPM %2d steps %2d slices (kick %d, snare %d, hat %d)\n", banks[i].name, banks[i].bpm,
               banks[i].steps, banks[i].nslices, bank_count_tag(&banks[i], TAG_KICK),
               bank_count_tag(&banks[i], TAG_SNARE), bank_count_tag(&banks[i], TAG_HAT));

    /* ---- the scripted session */
    song_default();
    ui_init();
    sync_core_init(1);
    int frames = TOTAL_MS * RATE / 1000;
    int16_t *pcm = malloc(frames * 4);
    int ev = 0, block = RATE / 100; /* 10 ms */
    double dsp_s = 0.0;
    for (int ms = 0, pos = 0; ms < TOTAL_MS; ms += 10, pos += block) {
        while (ev < NSCRIPT && script[ev].ms <= ms) {
            const Ev *e = &script[ev++];
            if (e->shot) {
                ui_draw(fb);
                snprintf(path, sizeof path, "%s/%s.ppm", out, e->shot);
                write_ppm(path, fb);
            }
            else
                ui_button(e->btn, e->down);
        }
        ui_tick(10);
        clock_t t0 = clock();
        engine_render(pcm + pos * 2, block);
        dsp_s += (double)(clock() - t0) / CLOCKS_PER_SEC;
    }
    snprintf(path, sizeof path, "%s/session.wav", out);
    write_wav(path, pcm, frames);
    int full = 0;
    double rms = 0;
    for (int i = 0; i < frames * 2; i++) {
        full += pcm[i] >= 32767 || pcm[i] <= -32768;
        rms += (double)pcm[i] * pcm[i];
    }
    rms = sqrt(rms / (frames * 2)) / 32768.0;
    printf("session: %.0f s, rms %.3f, %d full-scale samples (want 0)\n", TOTAL_MS / 1000.0, rms, full);
    printf("dsp: %.1f%% of real time on this host\n", 100.0 * dsp_s / (TOTAL_MS / 1000.0));
    free(pcm);

    /* ---- GRID with a full HIT cell at the break's own tempo plays it straight */
    int amen = -1;
    for (int i = 0; i < nbanks; i++)
        if (!strcmp(banks[i].name, "AMEN"))
            amen = i;
    int gb = amen >= 0 ? amen : 0;
    const Bank *b = &banks[gb];
    engine_set_playing(0);
    song_default();
    solo_channel(0);
    int *P = song.pat.param[0];
    P[B_BANK] = gb;
    P[B_MODE] = MODE_GRID;
    P[B_FIT] = 1;
    P[B_LEN] = 100;
    P[B_COMP] = 0;
    song.pat.cell[0][ROW_HIT] = (Cell){.on = 1, .steps = 16, .hits = 16, .rot = 0};
    song.bpm = b->bpm;
    {
        /* every slice plays once, and the first matches the loop exactly */
        float *y = malloc(b->len * sizeof(float));
        int seen[MAX_SLICES] = {0}, played = 0, last = -1;
        static int16_t buf[512];
        engine_set_playing(1);
        for (int i = 0; i < b->len; i += 256) {
            int k = b->len - i < 256 ? b->len - i : 256;
            engine_render(buf, k);
            for (int j = 0; j < k; j++)
                y[i + j] = buf[2 * j] / 32768.f;
            if (live.slice[0] != last) {
                last = live.slice[0];
                played += !seen[last];
                seen[last] = 1;
            }
        }
        engine_set_playing(0);
        double c = corr(y + 64, b->data + 64, b->start[1] - 128);
        /* slices sharing a step play as one */
        int want = 0;
        for (int i = 0; i < b->nslices; i++)
            want += i == 0 || floorf(b->at[i] + 0.5f) != floorf(b->at[i - 1] + 0.5f);
        printf("grid straight: %s at %.0f BPM, %d of %d steps with onsets played, first slice correlation %.3f "
               "(want all and over 0.99: %d)\n",
               b->name, b->bpm, played, want, c, played == want && c > 0.99);
        free(y);
    }

    /* ---- FIT: at double the tempo the same slice plays twice as fast */
    {
        song.bpm = b->bpm * 2.f;
        P[B_MODE] = MODE_FIX;
        P[B_SLICE] = 0;
        song.pat.cell[0][ROW_HIT] = (Cell){.on = 1, .steps = 16, .hits = 1, .rot = 0};
        int n = b->start[1] - b->start[0];
        float *y = malloc(n * sizeof(float));
        engine_set_playing(1);
        render_mono(y, n);
        engine_set_playing(0);
        int last = 0;
        for (int i = 0; i < n; i++)
            if (fabsf(y[i]) > 1e-4f)
                last = i;
        printf("fit: slice of %d samples played in %d at x2 tempo (want about half: %d)\n", n, last,
               last > n * 0.4 && last < n * 0.6);
        free(y);
    }

    /* ---- bit depth: a 4-bit slice has at most 16 levels, 1 bit three */
    song.bpm = 170.f;
    for (int bits = 1; bits <= 24; bits += bits < 4 ? 3 : bits < 16 ? 4 : 8) {
        P[B_BITS] = bits;
        P[B_SLICE] = 0;
        engine_set_playing(0);
        float *y = malloc(RATE / 4 * sizeof(float));
        engine_audition(0);
        render_mono(y, RATE / 4);
        int levels = 0;
        float seen[4096];
        for (int i = 0; i < RATE / 4 && levels < 4096; i++) {
            int dup = 0;
            for (int k = 0; k < levels && !dup; k++)
                dup = seen[k] == y[i];
            if (!dup)
                seen[levels++] = y[i];
        }
        printf("bits %2d: %d output levels\n", bits, levels);
        free(y);
    }
    P[B_BITS] = 24;

    /* ---- compressor: COMP 100 pulls the peak down and reports reduction */
    {
        float peak[2], gr = 0.f;
        for (int k = 0; k < 2; k++) {
            P[B_COMP] = k ? 100 : 0;
            float *y = malloc(RATE / 2 * sizeof(float));
            engine_audition(0);
            for (int i = 0; i < RATE / 2; i += 1024) {
                render_mono(y + i, RATE / 2 - i < 1024 ? RATE / 2 - i : 1024);
                if (k && live.gr[0] > gr)
                    gr = live.gr[0];
            }
            float rmsv = 0.f;
            for (int i = 0; i < RATE / 2; i++)
                rmsv += y[i] * y[i];
            peak[k] = sqrtf(rmsv / (RATE / 2));
            free(y);
        }
        printf("comp: rms %.3f -> %.3f with COMP 100, up to %.1f dB gain reduction (want over 6: %d)\n", peak[0],
               peak[1], gr, gr > 6.f);
        P[B_COMP] = 0;
    }

    /* ---- generator: in range, and different seeds differ, at every FEEL */
    {
        static Pattern a, c;
        int same = 0, bad = 0;
        for (int feel = 0; feel < NFEEL; feel++)
            for (unsigned s = 1; s < 200; s++) {
                pattern_generate(&a, s, feel, NULL);
                pattern_generate(&c, s + 1000, feel, NULL);
                same += !memcmp(&a, &c, sizeof a);
                song.pat = a;
                Pattern before = song.pat;
                song_clamp();
                bad += memcmp(&before, &song.pat, sizeof before) != 0;
            }
        printf("generator: 199 seeds, %d identical pairs, %d out of range (want 0 0)\n", same, bad);
    }

    /* ---- the FEELs: how many beats have one break for the kick, snare and ghosts,
     * kicks and ghosts off the backbeat, a running break that stays on the bar with
     * its backbeats in, a two-bar loop (the walk included), and the bass on the one */
    {
        static const char *const nm[NFEEL] = {"TIGHT", "LOOSE", "WILD"};
        enum { N = 1000 };
        int ok[NFEEL] = {0};
        for (int feel = 0; feel < NFEEL; feel++)
            for (unsigned s = 1; s <= N; s++) {
                Pattern p;
                pattern_generate(&p, s, feel, NULL);
                int good = p.param[0][B_BANK] == p.param[1][B_BANK] && p.param[0][B_BANK] == p.param[2][B_BANK];
                int walk = 0;
                for (int i = 0; i < 32; i++) {
                    int f[NV];
                    for (int v = 0; v < NV; v++) {
                        f[v] = 0;
                        for (int r = 0; r < NROW; r++)
                            f[v] |= p.cell[v][r].on && euclid_hit(&p.cell[v][r], i);
                    }
                    if (i % 16 == 4 || i % 16 == 12)
                        good &= !f[0] && f[1] && !f[2] && (!p.cell[3][ROW_HIT].on || f[3]);
                    walk += f[2];
                }
                good &= p.param[2][B_MODE] == MODE_WALK && walk % p.param[2][B_RANGE] == 0;
                for (int v = 0; v < NV; v++)
                    for (int r = 0; r < NROW; r++)
                        good &= !p.cell[v][r].on || 32 % p.cell[v][r].steps == 0;
                good &= !p.cell[3][ROW_HIT].on || banks[p.param[3][B_BANK]].steps % 16 == 0;
                good &= euclid_hit(&p.cell[V_BASS][ROW_HIT], 0);
                ok[feel] += good;
            }
        printf("feel: beats that fit together: %s %d, %s %d, %s %d of %d (want all TIGHT, fewest WILD: %d)\n", nm[0], ok[0],
               nm[1], ok[1], nm[2], ok[2], N, ok[0] == N && ok[1] < N && ok[2] < ok[1]);
    }

    /* ---- KEEP: each part alone stays as it was while the rest changes, and all six are the whole pattern */
    {
        int kept = 0, moved = 0, all = 0;
        static const int probe[NGEN][2] = {{-1, 0}, {0, B_SLICE}, {0, B_PITCH}, {V_BASS, S_LEN}, {V_BASS, S_CUT}, {V_BASS, S_ROOT}};
        for (int feel = 0; feel < NFEEL; feel++) {
            for (int g = 0; g < NGEN; g++) {
                int keep[NGEN] = {0}, v = probe[g][0], q = probe[g][1];
                keep[g] = 1;
                song_default();
                Pattern was = song.pat;
                if (v >= 0) /* a value the generator doesn't make */
                    was.param[v][q] = g == GEN_KEY ? 1 : g == GEN_BREAKS ? 5 : g == GEN_SOUND ? -3 : g == GEN_BASSLINE ? 1 : 99;
                Pattern p = was;
                pattern_generate(&p, 7, feel, keep);
                kept += v >= 0 ? p.param[v][q] == was.param[v][q] : !memcmp(p.cell, was.cell, sizeof p.cell[0] * NBRK);
                moved += memcmp(&p, &was, sizeof p) != 0;
            }
            int keep[NGEN] = {1, 1, 1, 1, 1, 1};
            Pattern p = song.pat;
            pattern_generate(&p, 7, feel, keep);
            all += !memcmp(p.cell, song.pat.cell, sizeof p.cell) && !memcmp(p.param, song.pat.param, sizeof p.param);
        }
        printf("keep: %d of 18 parts kept, the rest changed %d, everything kept %d (want 18 18 3)\n", kept, moved, all);
    }

    /* ---- save and load keep the pattern, banks by name */
    {
        song_default();
        song.pat.param[2][B_BITS] = 7;
        song.bpm = 163.5f;
        song.gen_feel = FEEL_LOOSE;
        song.gen_keep[GEN_KEY] = 1;
        slot_save(3);
        snprintf(path, sizeof path, "%s/test.sav", out);
        int ok = song_save(path);
        Song before = song;
        song_default();
        ok &= song_load(path);
        printf("save/load random settings: %d (want 1)\n", song.gen_feel == FEEL_LOOSE && song.gen_keep[GEN_KEY] == 1);
        printf("save/load: %d, same %d, bpm %.1f, bits %d, slot D used %d\n", ok,
               !memcmp(&before.pat, &song.pat, sizeof song.pat), song.bpm, song.pat.param[2][B_BITS],
               song.slot_used[3]);
    }

    /* ---- a v0.1 save (without the output settings) still loads, in stereo */
    {
        song_default();
        song.bpm = 151.f;
        song.out_mode = OUT_MONO_CLOCK;
        song_save(path);
        FILE *f = fopen(path, "rb");
        static unsigned char buf[sizeof(Song) + 4096];
        size_t got = fread(buf, 1, sizeof buf, f);
        fclose(f);
        uint32_t v1 = (uint32_t)offsetof(Song, out_mode);
        memcpy(buf + 4, &v1, 4);
        memmove(buf + v1, buf + sizeof(Song), got - sizeof(Song)); /* drop the new fields */
        char p1[600];
        snprintf(p1, sizeof p1, "%s/v01.sav", out);
        f = fopen(p1, "wb");
        fwrite(buf, 1, got - (sizeof(Song) - v1), f);
        fclose(f);
        song_default();
        int ok = song_load(p1);
        printf("save compat v0.1: %d, bpm %.0f, output %d, ppqn %d, pulse %d\n", ok, song.bpm, song.out_mode,
               clk_ppqn_value(song.clk_ppqn), song.clk_width);
    }

    /* ---- a v0.3 save (without the RANDOM page) loads, with its output settings */
    {
        song_default();
        song.bpm = 152.f;
        song.clk_ppqn = 5;
        song.gen_feel = FEEL_WILD;
        song_save(path);
        FILE *f = fopen(path, "rb");
        static unsigned char buf[sizeof(Song) + 4096];
        size_t got = fread(buf, 1, sizeof buf, f);
        fclose(f);
        uint32_t v2 = (uint32_t)offsetof(Song, gen_feel);
        memcpy(buf + 4, &v2, 4);
        memmove(buf + v2, buf + sizeof(Song), got - sizeof(Song));
        char p2[600];
        snprintf(p2, sizeof p2, "%s/v03.sav", out);
        f = fopen(p2, "wb");
        fwrite(buf, 1, got - (sizeof(Song) - v2), f);
        fclose(f);
        song_default();
        int ok = song_load(p2);
        printf("save compat v0.3: %d, bpm %.0f, ppqn %d, feel %d\n", ok, song.bpm, clk_ppqn_value(song.clk_ppqn),
               song.gen_feel);
    }

    /* ---- mono + clock: the pulses' count, spacing and width on the clock
     * side, nothing but pulses there, and the sound on the other side */
    {
        int16_t *pc = malloc(sizeof(int16_t) * 2 * 48000 * 4);
        static const int idx[4] = {1, 5, 6, 1}; /* 2, 24, 32 PPQN; the last on the left */
        for (int k = 0; k < 4; k++) {
            song_default();
            song.bpm = 120.f;
            song.pan[0] = -100, song.pan[1] = 100;
            song.out_mode = OUT_MONO_CLOCK;
            song.clk_ppqn = idx[k];
            song.clk_side = k == 3;
            engine_set_playing(0);
            engine_render(pc, 4800);
            engine_set_playing(1);
            engine_render(pc, 48000 * 4);
            int cs = k == 3 ? 0 : 1, edges = 0, prev = 0, width = 0, last = -1, other = 0;
            double gaps = 0;
            float apk = 0.f;
            for (int i = 0; i < 48000 * 4; i++) {
                int c = pc[2 * i + cs], hi = c > 16000;
                other += c != 0 && c != 31128;
                if (hi && !prev) {
                    if (last >= 0)
                        gaps += i - last;
                    last = i, edges++;
                }
                if (hi && edges == 1)
                    width++;
                prev = hi;
                if (abs(pc[2 * i + 1 - cs]) > apk)
                    apk = (float)abs(pc[2 * i + 1 - cs]);
            }
            printf("clock out: %d PPQN at 120 BPM on the %s -> %d pulses in 4 s, mean gap %.2f ms, width %.2f ms, "
                   "other values %d, sound peak %.2f\n",
                   clk_ppqn_value(idx[k]), cs ? "right" : "left", edges, gaps / (edges - 1) * 1000.0 / 48000,
                   width * 1000.0 / 48000, other, apk / 32768.f);
        }
        engine_set_playing(0);
        engine_render(pc, 24000);
        int any = 0;
        for (int i = 0; i < 24000; i++)
            any += pc[2 * i] > 16000; /* the last pass had the clock on the left */
        printf("clock out stopped: pulses %d (want 0)\n", any);
        free(pc);
        song_default();
    }

    /* ---- every bass voice sounds */
    {
        song_default();
        solo_channel(V_BASS);
        int quiet = 0;
        for (int w = 0; w < NWAVE_SYNTH + nbass; w++) {
            song.pat.param[V_BASS][S_WAVE] = w;
            song.pat.param[V_BASS][S_LEN] = 8;
            float *y = malloc(RATE / 4 * sizeof(float));
            engine_audition(V_BASS);
            render_mono(y, RATE / 4);
            float pk = 0.f;
            for (int i = 0; i < RATE / 4; i++)
                pk = fmaxf(pk, fabsf(y[i]));
            quiet += pk < 0.05f;
            free(y);
            for (int k = 0; k < 4; k++) { /* let it ring out */
                static int16_t tmp[4096];
                engine_render(tmp, 2048);
            }
        }
        printf("bass voices: %d, %d silent (want 0)\n", NWAVE_SYNTH + nbass, quiet);
    }

    /* ---- SELECT keeps the mutes and the mixer; so does its undo */
    {
        song_default();
        song.pat.mute[1] = song.pat.mute[V_BASS] = 1;
        song.solo[2] = 1;
        song.vol[0] = 33;
        song.pan[3] = -45;
        song.send[1] = 61;
        song.master = 71;
        song.glue = 12;
        song.master_drive = 27;
        song.verb_time = 64;
        song.verb_tone = 22;
        song.sweep_rate = 1;
        song.out_mode = 1;
        song.clk_ppqn = 5;
        Song mix = song;
        Pattern before = song.pat;
        ui_button(BTN_SELECT, 1);
        ui_button(BTN_SELECT, 0);
        int new_beat = memcmp(song.pat.cell, before.cell, sizeof before.cell) != 0;
        int mutes = !memcmp(song.pat.mute, mix.pat.mute, sizeof mix.pat.mute);
        int mixer = !memcmp(song.vol, mix.vol, sizeof mix.vol) && !memcmp(song.pan, mix.pan, sizeof mix.pan) &&
                    !memcmp(song.send, mix.send, sizeof mix.send) && !memcmp(song.solo, mix.solo, sizeof mix.solo) &&
                    song.master == mix.master && song.glue == mix.glue && song.master_drive == mix.master_drive &&
                    song.verb_time == mix.verb_time && song.verb_tone == mix.verb_tone &&
                    song.sweep_rate == mix.sweep_rate && song.bpm == mix.bpm && song.out_mode == mix.out_mode &&
                    song.clk_side == mix.clk_side && song.clk_ppqn == mix.clk_ppqn && song.clk_width == mix.clk_width;
        /* unmute one on the new beat, then undo: the undo keeps that too */
        song.pat.mute[1] = 0;
        ui_button(BTN_R2, 1);
        ui_button(BTN_SELECT, 1);
        ui_button(BTN_SELECT, 0);
        ui_button(BTN_R2, 0);
        int undone = !memcmp(song.pat.cell, before.cell, sizeof before.cell);
        int undo_mutes = song.pat.mute[1] == 0 && song.pat.mute[V_BASS] == 1;
        printf("select: new beat %d, mutes kept %d, mixer kept %d; undo back %d, mutes kept %d\n", new_beat, mutes,
               mixer, undone, undo_mutes);
    }

    /* ---- sync: a leader's packet sets our tempo */
    {
        song_default();
        song.sync_mode = SYNC_AUTO;
        sync_core_init(100);
        uint8_t pkt[SYNC_PKT_LEN];
        float save_bpm = song.bpm;
        song.bpm = 140.f;
        song.sync_mode = SYNC_LEAD;
        sync_core_init(5);
        sync_make_packet(pkt, 1000);
        song.bpm = save_bpm;
        song.sync_mode = SYNC_AUTO;
        sync_core_init(100);
        sync_handle_packet(pkt, sizeof pkt, 2000);
        printf("sync: bpm=%.1f following=%d\n", song.bpm, sync_status()->have_leader);
    }

    /* ---- sync timing over a slow, uneven network */
    {
        double mean, worst;
        float delay;
        sim_sync(1, &mean, &worst, &delay);
        printf("sync timing: packets 3-43 ms late, read every 33 ms -> off by %.2f ms on average, %.2f at worst, "
               "trip measured %.1f ms (want under 1 and 2: %d)\n",
               mean, worst, delay, mean < 1.0 && worst < 2.0);
        sim_sync(0, &mean, &worst, &delay);
        printf("sync timing, a leader without echo: off by %.2f ms on average (want under 6: %d)\n", mean, mean < 6.0);
    }

    /* ---- the USB clock link from a leading Brick (midi.c, link.c) */
    {
        static int16_t pcm[2048 * 2];
        const uint8_t start = 0xfa, stop = 0xfc, tick = 0xf8;
        aclock_init(RATE, 0); /* no audio clock: the engine's position less the latency */

        /* the Brick's MIDI clock: START plays from the first step, the tempo and
         * the phase follow, STOP stops */
        song_default();
        engine_init(RATE);
        engine_set_playing(0);
        midi_reset();
        midi_set_latency(0.f);
        uint64_t t = 1000000;
        midi_feed(&start, 1, t);
        int started = live.playing;
        engine_render(pcm, 64);
        int first = live.step == 0;
        double worst_clk = 0.0;
        for (int i = 1; i <= 24 * 16; i++) { /* 16 beats at 120 BPM: a tick each 20.833 ms */
            t += 20833;
            midi_feed(&tick, 1, t);
            engine_render(pcm, 1000);
            if (i > 24 * 12) {
                double err = fabs(engine_position() - i / 6.0);
                worst_clk = err > worst_clk ? err : worst_clk;
            }
        }
        float bpm_in = song.bpm;
        int following = midi_following();
        midi_feed(&stop, 1, t);
        printf("link clock: START plays %d from the first step %d, 120 BPM -> %.1f (%d), "
               "phase within %.3f steps (want under 0.1: %d), STOP stops %d\n",
               started, first, bpm_in, fabsf(bpm_in - 120.f) < 0.5f && following, worst_clk, worst_clk < 0.1,
               !live.playing);

        /* the leader's position: a Brick at 137.37 to 250 BPM sends where its
         * sound is every 20 ms; this one, stopped, joins it mid-song and holds it */
        static const double tempos[] = {137.37, 200.0, 224.5, 250.0};
        double worst_ms_at[4], worst_ms = 0.0, bpm = 0.0, lat = 1024.0 / RATE, lead0 = 37.25;
        int joined = 1, exact_tempo = 1;
        uint8_t msg[16];
        for (int k = 0; k < 4; k++) {
            bpm = tempos[k];
            song_default();
            engine_init(RATE);
            engine_set_playing(0);
            midi_reset();
            midi_set_latency((float)lat);
            t = 5000000;
            double worst = 0.0;
            for (int i = 0; i < 400; i++) { /* 8 s */
                double lead = lead0 + (double)(t - 5000000) * 1e-6 * bpm / 15.0;
                if (i > 150) {
                    double heard = engine_position() - lat * song.bpm / 15.0;
                    double e = fabs(lead - heard);
                    worst = e > worst ? e : worst;
                }
                int n = midi_link_pos(msg, sizeof msg, lead, bpm, 1);
                /* it arrives 0.15 to 0.45 ms after it was sent, at random, while this one plays on */
                int late = (int)(0.00015 * RATE) + rand() % (int)(0.0003 * RATE + 1);
                engine_render(pcm, late);
                midi_feed(msg, n, t + (uint64_t)late * 1000000 / RATE);
                if (i == 0)
                    joined &= live.playing;
                engine_render(pcm, RATE / 50 - late);
                t += 20000;
            }
            worst_ms_at[k] = worst * 15000.0 / bpm;
            worst_ms = fmax(worst_ms, worst_ms_at[k]);
            exact_tempo &= fabs(song.bpm - bpm) < 0.001;
        }
        int n = midi_link_pos(msg, sizeof msg, 0.0, bpm, 0);
        midi_feed(msg, n, t);
        int stops = !live.playing;
        midi_reset();
        printf("link sync: joins mid-song %d, the exact tempo %d, the sound within %.3f / %.3f / %.3f / %.3f ms of the "
               "leader's at 137.37 / 200 / 224.5 / 250 BPM (want under 0.25: %d), stops with it %d (want 1: %d)\n",
               joined, exact_tempo, worst_ms_at[0], worst_ms_at[1], worst_ms_at[2], worst_ms_at[3], worst_ms < 0.25,
               stops, joined && exact_tempo && worst_ms < 0.25 && stops);

        /* the USB descriptors, the same as a following Brick's: the head (12 bytes)
         * and the full- and high-speed counts (8), then the interface (9) and its
         * bulk OUT endpoint (7), for each speed */
        uint8_t d[256];
        int dn = link_descriptors(d, sizeof d), sn = link_strings(d + 128, 128);
        int desc = dn == 52 && d[0] == 3 && d[20 + 5] == 0xff && d[20 + 6] == LINK_SUBCLASS &&
                   d[20 + 7] == LINK_PROTOCOL && d[29 + 2] == 0x01 && d[29 + 3] == 2 && d[45 + 4] == 0 &&
                   d[45 + 5] == 2 && sn > 16;
        printf("link usb: descriptors %d (%d bytes), strings %d (want 1: %d)\n", desc, dn, sn > 16, desc);

        /* the SONG page says how the link is: here (no gadget set up), why not */
        song_default();
        ui_set_page(PAGE_SONG);
        ui_tick(10);
        ui_draw(fb);
        snprintf(path, sizeof path, "%s/song_link.ppm", out);
        write_ppm(path, fb);
        printf("link screen: state %d, why \"%s\"\n", link_follow_state(), link_why());
    }

    /* ---- the update prompt: A starts the install; the B that closes it doesn't roll a rhythm */
    {
        song_default();
        ui_set_page(PAGE_PATTERN);
        snprintf(fake_update.latest, sizeof fake_update.latest, "9.9.9");
        fake_update.state = UP_AVAILABLE;
        ui_set_update(&fake_update, fake_install);
        ui_tick(10);
        ui_draw(fb);
        int shown = (fb[120 * SCREEN_W + SCREEN_W / 2] & 0xffffff) == 0xff5a2a; /* the panel's orange border */
        snprintf(path, sizeof path, "%s/update.ppm", out);
        write_ppm(path, fb);
        ui_button(BTN_A, 1);
        ui_button(BTN_A, 0);
        ui_draw(fb);
        snprintf(path, sizeof path, "%s/update_install.ppm", out);
        write_ppm(path, fb);
        int started = fake_update.state == UP_INSTALLING;
        fake_update.state = UP_AVAILABLE;
        Pattern before = song.pat;
        ui_button(BTN_B, 1);
        ui_button(BTN_B, 0);
        ui_tick(10);
        ui_draw(fb);
        int closed = (fb[120 * SCREEN_W + SCREEN_W / 2] & 0xffffff) != 0xff5a2a;
        int same = !memcmp(&before, &song.pat, sizeof before);
        printf("update prompt: shown %d, A installs %d, B closes it %d, pattern untouched %d\n", shown, started, closed,
               same);
        ui_set_update(NULL, NULL);
    }
    breaks_free();
    return 0;
}
