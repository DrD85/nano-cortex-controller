// Loading a loop from the card into a looper part (looper.h looper_load_*, loop_parts.h, loop_wav.h; 2026-11-28
// draft) on the computer:
//   - a part is held only when it does not sound (the part that plays and sounds: refused, nothing changed); while it
//     is held no command, no take, no switch starts anything in it, and its buffer is the loader's;
//   - given, the loop is there in one render: a stopped loop of the given length, Play plays exactly the file (faded
//     in over the crossfade), an overdub on it lands in time (the round trip of a part never played too);
//   - dropped, the part is empty again; an ask nobody answers is withdrawn;
//   - the other part loads while one plays: what plays is not touched (frame for frame as without the load), a tap on
//     the part being loaded is ignored, after it the switch at the loop's end plays the loaded loop;
//   - a loader thread against a running audio thread with random taps: the loaded loop is the file exactly, the part
//     that plays sounds exactly as it would without the load;
//   - the file's checks: names, tempo (acid chunk, name), whole bars, titles.
// Run: components/nano_audio/test/run.sh
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "loop_parts.h"
#include "loop_wav.h"
#include "looper.h"

static int failures;
#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        printf((cond) ? "  ok    " : "  FAIL  "); printf(__VA_ARGS__);         \
        printf("\n"); if (!(cond)) failures++;                                 \
    } while (0)

#define RATE 48000
#define BLOCK 48
#define LAT 300

static int16_t file_sample(uint32_t f, int c, int which)   // "the file": a loop that is not silence anywhere
{
    uint32_t x = f * 2654435761u + (uint32_t)(2 * which + c) * 40503u;
    x ^= x >> 13;
    x *= 0x5bd1e995u;
    x ^= x >> 15;
    return (int16_t)((int)(x & 0x3fff) - 0x2000 + (c ? 300 : -300));
}

static void fill(looper_t *lp, uint32_t len, int which)   // the loader: in pieces, as the board's task
{
    for (uint32_t from = 0; from < len; from += 2048)
        for (uint32_t f = from; f < len && f < from + 2048; f++)
            for (int c = 0; c < 2; c++) lp->base[2 * f + c] = file_sample(f, c, which);
}

// ---- one looper ----

static looper_t L;
static void run1(uint32_t frames, float level, float *out_all, uint32_t *out_n)
{
    float in[2 * BLOCK], out[2 * BLOCK];
    for (uint32_t k = 0; k < frames; k += BLOCK) {
        for (int i = 0; i < 2 * BLOCK; i++) in[i] = level;
        looper_process(&L, in, out, BLOCK);
        if (out_all) { memcpy(out_all + 2 * *out_n, out, sizeof(out)); *out_n += BLOCK; }
    }
}

static void test_one(void)
{
    printf("== one part: held, filled, given\n");
    static int16_t mem[RATE * 3 * 4];
    looper_init(&L, mem, RATE * 3, RATE);
    looper_set_latency(&L, LAT);
    looper_info_t li;
    looper_get_info(&L, &li);
    uint32_t max = li.max_len;

    // an ask nobody answers (no audio): withdrawn
    bool asked = looper_load_ask(&L), again = looper_load_ask(&L);
    CHECK(asked && !again, "an ask; a second one while it is open is refused");
    CHECK(looper_load_cancel(&L) && looper_load_state(&L) == LOOPER_LOAD_NONE, "... not answered: withdrawn");

    // a loop that plays: refused, nothing changed
    looper_command(&L, LOOPER_CMD_REC_DUB);
    run1(RATE / 2, 0.3f, NULL, NULL);
    looper_command(&L, LOOPER_CMD_REC_DUB);
    run1(RATE / 4, 0, NULL, NULL);
    looper_get_info(&L, &li);
    uint32_t len0 = li.len, edit0 = looper_edit_count(&L);
    looper_load_ask(&L);
    run1(BLOCK, 0, NULL, NULL);
    looper_get_info(&L, &li);
    CHECK(looper_load_state(&L) == LOOPER_LOAD_REFUSED && li.state == LOOPER_PLAY && li.len == len0 && !li.loading &&
          looper_edit_count(&L) == edit0, "a part that plays: refused, its loop as it was (%u frames)", li.len);
    CHECK(looper_load_cancel(&L) && looper_load_state(&L) == LOOPER_LOAD_NONE, "... the refusal taken back");

    // stopped, still fading out: refused; faded out: held
    looper_command(&L, LOOPER_CMD_PLAY_STOP);
    looper_load_ask(&L);
    run1(BLOCK, 0, NULL, NULL);
    CHECK(looper_load_state(&L) == LOOPER_LOAD_REFUSED, "stopped but still fading out: refused");
    looper_load_cancel(&L);
    run1(RATE / 50, 0, NULL, NULL);
    looper_save_t sv;
    CHECK(looper_save_begin(&L, &sv), "faded out: a copy for saving begins");
    looper_load_ask(&L);
    run1(BLOCK, 0, NULL, NULL);
    looper_get_info(&L, &li);
    CHECK(looper_load_state(&L) == LOOPER_LOAD_HELD && li.state == LOOPER_EMPTY && li.loading && !li.len,
          "faded out: held, empty");
    CHECK(!looper_save_same(&L, &sv), "... the copy being saved knows the loop went");

    // held: nothing starts in it, its buffer is the loader's
    fill(&L, RATE, 1);
    looper_command(&L, LOOPER_CMD_REC_DUB);
    looper_command(&L, LOOPER_CMD_PLAY_STOP);
    float o[2 * RATE];
    uint32_t on = 0;
    run1(RATE / 4, 0.5f, o, &on);
    bool silent = true;
    for (uint32_t i = 0; i < 2 * on; i++) silent = silent && o[i] == 0;
    bool kept = true;
    for (uint32_t f = 0; f < RATE; f++) kept = kept && L.base[2 * f] == file_sample(f, 0, 1) && L.base[2 * f + 1] == file_sample(f, 1, 1);
    looper_get_info(&L, &li);
    CHECK(li.state == LOOPER_EMPTY && silent && kept, "held: Rec and Play do nothing, silence, the buffer as the loader wrote it");
    L.set_latency = 0;   // (the part was used with LAT: a new round trip must be taken at the give)
    looper_set_latency(&L, LAT + 7);

    // given: a stopped loop of that length in one render
    looper_load_give(&L, RATE, 24000);
    run1(BLOCK, 0, NULL, NULL);
    looper_get_info(&L, &li);
    CHECK(looper_load_state(&L) == LOOPER_LOAD_NONE && li.state == LOOPER_STOP && li.len == RATE && !li.loading && L.bar == 24000,
          "given: a stopped loop of %u frames (bar %u) in one render", li.len, L.bar);
    CHECK(L.latency == LAT + 7, "... with the round trip as it is now (%u)", L.latency);

    // Play: exactly the file, faded in over the crossfade, from the top; the second pass exactly
    looper_command(&L, LOOPER_CMD_PLAY_STOP);
    static float o2[2 * RATE * 2 + 2 * BLOCK];
    on = 0;
    run1(2 * RATE, 0, o2, &on);
    int worst = 0;
    uint32_t xf = L.xfade;
    for (uint32_t k = xf; k < 2 * RATE; k++)
        for (int c = 0; c < 2; c++) {
            int d = abs((int)lrintf(o2[2 * k + c] * 32768.0f) - file_sample(k % RATE, c, 1));
            if (d > worst) worst = d;
        }
    CHECK(worst <= 1, "Play: the file exactly (after the %u-frame fade in), twice round (largest difference %d)", xf, worst);
    CHECK(fabsf(o2[0]) < 0.001f, "... faded in from silence (first frame %.4f)", o2[0]);
    looper_get_info(&L, &li);
    CHECK(li.state == LOOPER_PLAY && li.passes == 2, "... it plays, %u passes", li.passes);

    // an overdub on the loaded loop: in time (latency LAT + 7 behind the play position)
    run1(RATE - li.pos, 0, NULL, NULL);   // (to the top)
    looper_command(&L, LOOPER_CMD_REC_DUB);
    float in[2 * BLOCK], out[2 * BLOCK];
    uint32_t mark = 1000 - 1000 % BLOCK;
    run1(mark, 0, NULL, NULL);
    for (int i = 0; i < 2 * BLOCK; i++) in[i] = i < 2 ? 0.5f : 0;   // one click, at frame `mark` of the pass
    looper_process(&L, in, out, BLOCK);
    run1(RATE - mark - BLOCK, 0, NULL, NULL);
    looper_command(&L, LOOPER_CMD_REC_DUB);
    run1(BLOCK, 0, NULL, NULL);
    uint32_t want = (mark + RATE - (LAT + 7)) % RATE, found = 0;
    for (uint32_t f = 0; f < RATE; f++) if (abs(L.layer[2 * f]) > 8000) found = f;
    CHECK(found == want, "an overdub on it lands where it was played (frame %u, want %u)", found, want);

    // dropped: empty again
    looper_command(&L, LOOPER_CMD_PLAY_STOP);
    run1(RATE / 50, 0, NULL, NULL);
    asked = looper_load_ask(&L);
    CHECK(asked, "a second load ...");
    run1(BLOCK, 0, NULL, NULL);
    CHECK(looper_load_state(&L) == LOOPER_LOAD_HELD && !looper_load_cancel(&L), "... held (a cancel now says: give or drop)");
    looper_load_drop(&L);
    run1(BLOCK, 0, NULL, NULL);
    looper_get_info(&L, &li);
    CHECK(looper_load_state(&L) == LOOPER_LOAD_NONE && li.state == LOOPER_EMPTY && !li.loading, "dropped: empty, not held");
    looper_command(&L, LOOPER_CMD_REC_DUB);
    run1(BLOCK, 0.1f, NULL, NULL);
    looper_get_info(&L, &li);
    CHECK(li.state == LOOPER_REC, "... a take starts there again");
    looper_command(&L, LOOPER_CMD_CLEAR);
    run1(BLOCK, 0, NULL, NULL);

    // too long: not taken (the part stays empty)
    looper_load_ask(&L);
    run1(BLOCK, 0, NULL, NULL);
    looper_load_give(&L, max + 1, 0);
    run1(BLOCK, 0, NULL, NULL);
    looper_get_info(&L, &li);
    CHECK(li.state == LOOPER_EMPTY && !li.loading && looper_load_state(&L) == LOOPER_LOAD_NONE, "longer than the part holds (%u > %u): not taken, empty", max + 1, max);
    looper_load_ask(&L);
    run1(BLOCK, 0, NULL, NULL);
    looper_load_give(&L, max, 0);
    run1(BLOCK, 0, NULL, NULL);
    looper_get_info(&L, &li);
    CHECK(li.state == LOOPER_STOP && li.len == max, "... the longest it holds (%u frames, %.2f s) taken", li.len, li.len / (float)RATE);
}

// ---- two parts ----

static loop_parts_t P, R;   // R: the same without the load (the reference)
static void run2(loop_parts_t *p, uint32_t frames, float level, float *out_all, uint32_t *out_n)
{
    float in[2 * BLOCK], out[2 * BLOCK];
    for (uint32_t k = 0; k < frames; k += BLOCK) {
        for (int i = 0; i < 2 * BLOCK; i++) in[i] = level;
        loop_parts_process(p, in, out, BLOCK);
        if (out_all) { memcpy(out_all + 2 * *out_n, out, sizeof(out)); *out_n += BLOCK; }
    }
}

static void test_parts(void)
{
    printf("== the other part loads while one plays\n");
    static int16_t mem[RATE * 2 * 8], mem_r[RATE * 2 * 8], pre[LOOP_PRE * 2], pre_r[LOOP_PRE * 2];
    loop_parts_init(&P, mem, RATE * 2, RATE, pre);
    loop_parts_init(&R, mem_r, RATE * 2, RATE, pre_r);
    for (int k = 0; k < 2; k++) looper_set_latency(&P.part[k], LAT), looper_set_latency(&R.part[k], LAT);
    // part A: a take of 0.5 s in both
    for (int r = 0; r < 2; r++) {
        loop_parts_t *p = r ? &R : &P;
        loop_parts_command(p, LOOPER_CMD_REC_DUB);
        run2(p, RATE / 2, 0.25f, NULL, NULL);
        loop_parts_command(p, LOOPER_CMD_REC_DUB);
        run2(p, BLOCK, 0, NULL, NULL);
    }
    loop_parts_info_t pi;
    loop_parts_info(&P, &pi);
    CHECK(pi.active == 0 && pi.part[0].state == LOOPER_PLAY, "A plays (%u frames)", pi.part[0].len);

    // B: held at once (it does not play), A untouched
    looper_t *b = &P.part[1];
    looper_load_ask(b);
    static float op[2 * RATE * 4], orf[2 * RATE * 4];
    uint32_t np = 0, nr = 0;
    run2(&P, BLOCK, 0, op, &np);
    run2(&R, BLOCK, 0, orf, &nr);
    CHECK(looper_load_state(b) == LOOPER_LOAD_HELD, "B (not playing) held at the next render");
    loop_parts_choose(&P, 1);   // a tap on B while it loads: ignored
    fill(b, RATE, 2);
    run2(&P, RATE / 2, 0, op, &np);
    run2(&R, RATE / 2, 0, orf, &nr);
    loop_parts_info(&P, &pi);
    CHECK(pi.active == 0 && pi.next == -1 && pi.part[1].loading, "a tap on B while it is loaded: ignored, A plays on");
    looper_load_give(b, RATE * 3 / 4, 0);
    run2(&P, BLOCK, 0, op, &np);
    run2(&R, BLOCK, 0, orf, &nr);
    loop_parts_info(&P, &pi);
    CHECK(pi.part[1].state == LOOPER_STOP && pi.part[1].len == RATE * 3 / 4 && !pi.part[1].loading, "given: B holds a stopped loop of %u frames", pi.part[1].len);
    CHECK(np == nr && !memcmp(op, orf, sizeof(float) * 2 * np), "A sounded frame for frame as without the load (%u frames)", np);

    // tap B: at A's end, B from the top at full level - the loaded loop
    loop_parts_choose(&P, 1);
    uint32_t to_end = pi.part[0].len - pi.part[0].pos;
    np = 0;
    run2(&P, to_end + RATE / 2, 0, op, &np);
    loop_parts_info(&P, &pi);
    int worst = 0;
    uint32_t at = to_end - to_end % BLOCK;   // (the switch is in the block that holds A's end; B starts there)
    uint32_t start = 0;
    for (uint32_t k = 0; k < np && !start; k++) if (lrintf(op[2 * k] * 32768.0f) == file_sample(0, 0, 2) && lrintf(op[2 * k + 2] * 32768.0f) == file_sample(1, 0, 2)) start = k;
    for (uint32_t k = start; k < start + RATE / 4; k++)
        for (int c = 0; c < 2; c++) {
            int d = abs((int)lrintf(op[2 * k + c] * 32768.0f) - file_sample(k - start, c, 2));
            if (d > worst) worst = d;
        }
    CHECK(pi.active == 1 && pi.part[1].state == LOOPER_PLAY && start >= at && start <= at + BLOCK && worst <= 1,
          "tap on B: at A's end (frame %u) B plays the loaded loop from the top, at full level (largest difference %d)", start, worst);

    // loading into the part that plays: refused; stopped: held, and a Rec meanwhile starts nothing
    looper_load_ask(b);
    run2(&P, BLOCK, 0, NULL, NULL);
    CHECK(looper_load_state(b) == LOOPER_LOAD_REFUSED, "into the part that plays: refused");
    looper_load_cancel(b);
    loop_parts_command(&P, LOOPER_CMD_PLAY_STOP);
    run2(&P, RATE / 50, 0, NULL, NULL);
    looper_load_ask(b);
    run2(&P, BLOCK, 0, NULL, NULL);
    loop_parts_command(&P, LOOPER_CMD_REC_DUB);
    run2(&P, RATE / 10, 0.3f, NULL, NULL);
    loop_parts_info(&P, &pi);
    CHECK(looper_load_state(b) == LOOPER_LOAD_HELD && pi.part[1].state == LOOPER_EMPTY && pi.active == 1,
          "the part that plays, stopped: held, a Rec meanwhile starts no take (load %d, B %d, active %d)", looper_load_state(b), pi.part[1].state, pi.active);
    fill(b, RATE / 2, 3);
    looper_load_give(b, RATE / 2, 12000);
    run2(&P, BLOCK, 0, NULL, NULL);
    loop_parts_command(&P, LOOPER_CMD_PLAY_STOP);
    np = 0;
    run2(&P, RATE / 2, 0, op, &np);
    worst = 0;
    for (uint32_t k = P.part[1].xfade + BLOCK; k < RATE / 2 - BLOCK; k++) {
        int d = abs((int)lrintf(op[2 * k] * 32768.0f) - file_sample(k, 0, 3));
        if (d > worst) worst = d;
    }
    loop_parts_info(&P, &pi);
    CHECK(pi.part[1].state == LOOPER_PLAY && pi.part[1].len == RATE / 2 && worst <= 1, "... given, Play plays it (largest difference %d)", worst);
}

// ---- a loader thread against a running audio thread ----

static loop_parts_t TP, TR;
static atomic_int t_stop;
static atomic_uint t_renders;
static atomic_int t_bad;               // frames where A sounded other than without the load
static atomic_int t_taps;

static void *audio_thread(void *arg)
{
    float in[2 * BLOCK], out[2 * BLOCK], ref[2 * BLOCK];
    uint32_t seed = 7;
    memset(in, 0, sizeof(in));
    while (!atomic_load(&t_stop)) {
        // A stopped and started now and then, in both alike (the commands of the part that plays)
        seed = seed * 1664525u + 1013904223u;
        if ((seed >> 24) == 3) {
            loop_parts_command(&TP, LOOPER_CMD_PLAY_STOP);
            loop_parts_command(&TR, LOOPER_CMD_PLAY_STOP);
            atomic_fetch_add(&t_taps, 1);
        }
        loop_parts_process(&TP, in, out, BLOCK);
        loop_parts_process(&TR, in, ref, BLOCK);
        if (TP.active != 0 || memcmp(out, ref, sizeof(out))) atomic_fetch_add(&t_bad, 1);
        atomic_fetch_add(&t_renders, 1);
        if (atomic_load(&t_renders) % 64 == 0) usleep(30);
    }
    return NULL;
}

static void test_threads(void)
{
    printf("== a loader thread against a running audio thread\n");
    static int16_t mem[RATE * 2 * 8], mem_r[RATE * 2 * 8], pre[LOOP_PRE * 2], pre_r[LOOP_PRE * 2];
    loop_parts_init(&TP, mem, RATE * 2, RATE, pre);
    loop_parts_init(&TR, mem_r, RATE * 2, RATE, pre_r);
    float in[2 * BLOCK], out[2 * BLOCK];
    for (int r = 0; r < 2; r++) {   // A: a take, playing, in both
        loop_parts_t *p = r ? &TR : &TP;
        for (int i = 0; i < 2 * BLOCK; i++) in[i] = 0.2f;
        loop_parts_command(p, LOOPER_CMD_REC_DUB);
        for (int k = 0; k < RATE / 2 / BLOCK; k++) loop_parts_process(p, in, out, BLOCK);
        loop_parts_command(p, LOOPER_CMD_REC_DUB);
        memset(in, 0, sizeof(in));
        loop_parts_process(p, in, out, BLOCK);
    }
    pthread_t th;
    pthread_create(&th, NULL, audio_thread, NULL);
    int loads = 0, exact = 0, refused = 0;
    looper_t *b = &TP.part[1];
    for (int round = 0; round < 40; round++) {
        if (!looper_load_ask(b)) { usleep(200); continue; }
        int st;
        while ((st = looper_load_state(b)) == LOOPER_LOAD_ASK) usleep(50);
        if (st == LOOPER_LOAD_REFUSED) { refused++; looper_load_cancel(b); usleep(500); continue; }
        uint32_t len = RATE / 4 + (uint32_t)(round * 997) % (RATE / 2);
        for (uint32_t from = 0; from < len; from += 4096) {   // in pieces, with pauses (as the card)
            for (uint32_t f = from; f < len && f < from + 4096; f++)
                for (int c = 0; c < 2; c++) b->base[2 * f + c] = file_sample(f, c, 10 + round);
            usleep(20);
        }
        looper_load_give(b, len, 0);
        while (looper_load_state(b) != LOOPER_LOAD_NONE) usleep(50);
        loads++;
        looper_info_t li;
        looper_get_info(b, &li);
        bool same = li.len == len;
        for (uint32_t f = 0; f < len && same; f++)
            same = b->base[2 * f] == file_sample(f, 0, 10 + round) && b->base[2 * f + 1] == file_sample(f, 1, 10 + round);
        exact += same;
        usleep(2000);
    }
    atomic_store(&t_stop, 1);
    pthread_join(th, NULL);
    CHECK(loads >= 10 && exact == loads && refused == 0 && atomic_load(&t_bad) == 0,
          "%d loads into B (%d refused), each exactly the file: %d; A sounded as without them in every render (%d not); "
          "%u renders, A stopped / started %d times", loads, refused, exact, atomic_load(&t_bad), atomic_load(&t_renders),
          atomic_load(&t_taps));
}

// ---- the files ----

static void test_files(void)
{
    printf("== the files\n");
    static const char *const GOOD[] = { "Loop 0007 A, 120 BPM, 4 bars.wav", "Funk Groove E9.wav", "Rock & Roll (take 2).WAV",
                                        "It's_96 bpm+.wav", "Loop 0003 B, 8.3 s, 2026-11-28 09.05.wav" };
    static const char *const BAD[] = { "../x.wav", "a/b.wav", ".hidden.wav", " lead.wav", "x.mp3", "a..b.wav", "\xC3\xA4.wav", "q?.wav",
                                       "x:.wav", ".wav", "save.tmp", "upload.tmp" };
    int good = 0, bad = 0;
    for (size_t i = 0; i < sizeof(GOOD) / sizeof(GOOD[0]); i++) good += loop_wav_file_ok(GOOD[i]);
    for (size_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i++) bad += !loop_wav_file_ok(BAD[i]);
    CHECK(good == (int)(sizeof(GOOD) / sizeof(GOOD[0])) && bad == (int)(sizeof(BAD) / sizeof(BAD[0])),
          "names: %d of %zu loops taken, %d of %zu others refused", good, sizeof(GOOD) / sizeof(GOOD[0]), bad, sizeof(BAD) / sizeof(BAD[0]));
    char longest[LOOP_WAV_NAME_MAX + 1];
    memset(longest, 'a', LOOP_WAV_NAME_MAX);
    strcpy(longest + LOOP_WAV_NAME_MAX - 4, ".wav");
    CHECK(!loop_wav_file_ok(longest), "... a name of %d bytes refused", LOOP_WAV_NAME_MAX);

    uint8_t h[LOOP_WAV_HEAD];
    loop_wav_header(h, 192000, RATE, 92.5f, 16, 4);
    float t1 = loop_wav_tempo(h, sizeof(h), "x.wav");
    loop_wav_header(h, 192000, RATE, 0, 0, 4);
    float t2 = loop_wav_tempo(h, sizeof(h), "Funk 96 BPM.wav"), t3 = loop_wav_tempo(h, sizeof(h), "funk_96bpm.wav"),
          t4 = loop_wav_tempo(h, sizeof(h), "Funk Groove E9.wav"), t5 = loop_wav_tempo(NULL, 0, "Loop 0012 B, 92.5 BPM, 1 bar.wav"),
          t6 = loop_wav_tempo(h, sizeof(h), "BPM.wav"), t7 = loop_wav_tempo(h, sizeof(h), "Take 900 BPM.wav");
    CHECK(t1 == 92.5f && t2 == 96 && t3 == 96 && t4 == 0 && t5 == 92.5f && t6 == 0 && t7 == 0,
          "tempo: acid chunk %.1f, names %.0f / %.0f / none %.0f / %.1f / none %.0f / out of range %.0f", t1, t2, t3, t4, t5, t6, t7);
    uint8_t cut[40];
    memcpy(cut, h, sizeof(cut));
    CHECK(loop_wav_tempo(cut, sizeof(cut), "x.wav") == 0, "... a header cut short: no tempo, no read past it");

    uint32_t len;
    unsigned bars = loop_wav_fit(384000, 96000, &len);
    CHECK(bars == 4 && len == 384000, "whole bars: 4 bars of 120 BPM exactly (%u, %u frames)", bars, len);
    bars = loop_wav_fit(384000 + 300, 96000, &len);
    unsigned b2 = loop_wav_fit(384000 - 480, 96000, &len);
    uint32_t len2 = len;
    CHECK(bars == 4 && b2 == 4 && len2 == 384000, "... within 10 ms: whole bars, the length made exact (%u, %u)", bars, b2);
    bars = loop_wav_fit(384000 + 481, 96000, &len);
    CHECK(bars == 0 && len == 384481, "... 481 frames off: free length (%u frames kept)", len);
    bars = loop_wav_fit(4 * 120000, 96000, &len);   // 96 BPM, 4 bars, in 120: 5 bars - fits whole bars of the Nano's tempo
    CHECK(bars == 5, "a 96 BPM loop of 4 bars is 5 bars of 120 BPM: it fits (%u)", bars);
    bars = loop_wav_fit(3 * 124138, 96000, &len);   // 92.8 BPM, 3 bars: no whole bars of 120
    CHECK(bars == 0 && len == 3 * 124138, "92.8 BPM, 3 bars, in 120 BPM: free length");
    CHECK(loop_wav_fit(384000, 0, &len) == 0 && len == 384000, "the Nano's tempo not known: free length");
    CHECK(loop_wav_fit(30000, 96000, &len) == 0, "shorter than half a bar: free length");

    char t[48];
    bool own;
    loop_wav_title(t, sizeof(t), "Loop 0007 A, 120 BPM, 4 bars, 2026-11-28 14.05.wav", &own);
    CHECK(!strcmp(t, "Loop 7 \xC2\xB7 A") && own, "title \"%s\" (the board's own)", t);
    loop_wav_title(t, sizeof(t), "Funk Groove E9.wav", &own);
    CHECK(!strcmp(t, "Funk Groove E9") && !own, "title \"%s\" (from the Mac)", t);
    loop_wav_title(t, sizeof(t), "Loop 12.wav", &own);
    CHECK(!strcmp(t, "Loop 12") && !own, "title \"%s\" (a Mac file named Loop ...)", t);
}

int main(void)
{
    test_one();
    test_parts();
    test_threads();
    test_files();
    printf(failures ? "\n%d FAILED\n" : "\nall passed\n", failures);
    return failures != 0;
}
