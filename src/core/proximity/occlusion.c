/*
 * occlusion.c — PROTOTYPE (branch test/occlusion-prototype).
 *
 * Stores per-client occlusion percentages reported by the game mod and
 * builds the probe list the mod has to trace. Contract and data flow: see
 * occlusion.h and doku/aenderungen/061-occlusion-machbarkeit.md.
 *
 * Thread contract:
 *   - HTTP listener thread: occlusion_store_from_text, occlusion_format_probes
 *     (g_probeSnap is only touched there — the listener handles one
 *     connection at a time).
 *   - Callback thread (audio_compute_client): occlusion_get + occlusion_apply.
 *   - Value and timestamp are two independent atomics; a torn pair only means
 *     one recompute uses a value that is at most one POST (~30 ms) old.
 *   - No TS API, no locks besides player_table's own short copy lock.
 */
#include "core/proximity/occlusion.h"
#include "core/proximity/player_table.h"
#include "core/proximity/proximity_math.h"
#include "core/proximity/talk_state.h"
#include "core/proximity/voice_cap.h"

#include <windows.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile long g_occPct[OCCLUSION_MAX_CLIENT_ID];
static volatile long g_occTick[OCCLUSION_MAX_CLIENT_ID]; /* low 32 bits of ms tick */
/* v2 (072). One entry = pct, tick, kind, room, relay; published as a unit with a
   per-client seqlock (odd = write in progress). The writers - HTTP listener
   (occlusion_store_from_text), the switch-off path (occlusion_clear) and the
   client-left path (occlusion_forget_client, TS callback thread, 112) - are
   serialized by g_occWriteLock, so the seqlock always has a single writer; the
   readers (audio compute) never take the lock, they retry. The audio/playback
   thread must never call a writer. */
static volatile long g_occSeq[OCCLUSION_MAX_CLIENT_ID];
/* 112: tick of the last occlusion_forget_client per ID (0 = never). A reply the
   mod built before the client left can still arrive; stores for this ID are
   dropped for OCCLUSION_FORGET_BLOCK_MS so the forgotten value is not revived. */
static volatile long g_occForgot[OCCLUSION_MAX_CLIENT_ID];
#define OCCLUSION_FORGET_BLOCK_MS 500
static CRITICAL_SECTION g_occWriteLock;
static INIT_ONCE g_occWriteLockOnce = INIT_ONCE_STATIC_INIT;
static volatile long g_occEnabled = 0; /* root-channel switch, default off */

static BOOL CALLBACK occ_write_lock_init_once(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_occWriteLock);
    return TRUE;
}

static void occ_write_lock(void) {
    InitOnceExecuteOnce(&g_occWriteLockOnce, occ_write_lock_init_once, NULL, NULL);
    EnterCriticalSection(&g_occWriteLock);
}
static volatile long g_occKind[OCCLUSION_MAX_CLIENT_ID];
static volatile long g_occRoom[OCCLUSION_MAX_CLIENT_ID];   /* 0..100 */
static volatile long g_occRelay[OCCLUSION_MAX_CLIENT_ID][3]; /* Unreal cm */
static volatile long g_occRelayValid[OCCLUSION_MAX_CLIENT_ID];
static volatile long g_occWallS[OCCLUSION_MAX_CLIENT_ID]; /* 113: wall strength x1000, 0 = no wall data */
static volatile long g_occWallN[OCCLUSION_MAX_CLIENT_ID]; /* 113: walls measured */
/* B1 smoothing state (072), see occlusion_smooth. */
static volatile long g_smTick[OCCLUSION_MAX_CLIENT_ID];
static volatile long g_smGain[OCCLUSION_MAX_CLIENT_ID];
static volatile long g_smLogCut[OCCLUSION_MAX_CLIENT_ID];
static volatile long g_smRelayW[OCCLUSION_MAX_CLIENT_ID];
static volatile long g_smRoom[OCCLUSION_MAX_CLIENT_ID];
static volatile long g_smRelayKnown[OCCLUSION_MAX_CLIENT_ID];
static volatile long g_smRelay[OCCLUSION_MAX_CLIENT_ID][3];

/* HTTP thread only. */
static PlayerEntry g_probeSnap[PLAYER_TABLE_MAX_PLAYERS];

/* 112: probe candidates of one reply (HTTP thread only). */
enum { OCC_CLASS_TALK = 0, OCC_CLASS_RECENT = 1, OCC_CLASS_SILENT = 2 };
typedef struct OccProbeCand {
    int idx;       /* into g_probeSnap */
    float dist;    /* meters */
    float urgency; /* age / wanted interval; >= 1 = due */
    int cls;       /* OCC_CLASS_* */
    int taken;
} OccProbeCand;
static OccProbeCand g_probeCand[PLAYER_TABLE_MAX_PLAYERS];

/* 112: listener hear limits from the audio pass (callback thread writes, HTTP
   thread reads). Centimeters as integers, so each value is one atomic. */
static volatile long g_hearKnown = 0;
static volatile long g_hearCapCm = 0;
static volatile long g_hearAddCm = 0;

/* Age in ms of a stored tick (low 32 bits of the ms clock on Windows); a tick
   newer than nowMs counts as age 0. tick must not be 0 ("never"). */
static unsigned long occ_tick_age(long tick, unsigned long long nowMs) {
    const unsigned long age = ((unsigned long)nowMs - (unsigned long)tick) & 0xFFFFFFFFUL;
    return age >= 0x80000000UL ? 0UL : age;
}

/* 112: 1 while fresh, then a linear fade to 0 at OCCLUSION_HOLD_END_MS. */
static float occ_hold_scale(unsigned long age) {
    if (age <= OCCLUSION_STALE_MS) {
        return 1.0f;
    }
    if (age >= OCCLUSION_HOLD_END_MS) {
        return 0.0f;
    }
    return (float)(OCCLUSION_HOLD_END_MS - age) / (float)(OCCLUSION_HOLD_END_MS - OCCLUSION_STALE_MS);
}

int occlusion_store_from_text(const char* body, unsigned long long nowMs) {
    if (!body) {
        return -1;
    }
    const char* p = strstr(body, "OCC=");
    if (!p) {
        return -1;
    }
    p += 4;

    /* Writers serialized; a store that lost the race against switch-off is dropped
       instead of surviving the clear with a fresh timestamp (review 2026-10-20). */
    occ_write_lock();
    if (InterlockedCompareExchange(&g_occEnabled, 0, 0) == 0) {
        LeaveCriticalSection(&g_occWriteLock);
        return 0;
    }
    int stored = 0;
    for (;;) {
        char* end = NULL;
        const long cid = strtol(p, &end, 10);
        if (end == p || *end != ':') {
            break;
        }
        p = end + 1;
        long pct = strtol(p, &end, 10);
        if (end == p) {
            break;
        }
        p = end;
        /* Tolerate a decimal tail ("80.0" / "80,0") — integer part counts. */
        if (*p == '.' || *p == ',') {
            p++;
            while (*p >= '0' && *p <= '9') {
                p++;
            }
        }
        if (pct < 0) {
            pct = 0;
        }
        if (pct > 100) {
            pct = 100;
        }
        /* v2 tail (072): ":<kind>:<room>:<x>,<y>,<z>" - every part optional. */
        long kind = pct > 0 ? OCCLUSION_KIND_TRANSMIT : OCCLUSION_KIND_NONE;
        long room = 0;
        long relay[3] = { 0, 0, 0 };
        long relayValid = 0;
        float wallS = 1.0f; /* 113 */
        int wallN = 0;
        if (*p == ':') {
            p++;
            if (*p == 'N' || *p == 'n') {
                kind = OCCLUSION_KIND_NONE;
                p++;
            }
            else if (*p == 'T' || *p == 't') {
                kind = OCCLUSION_KIND_TRANSMIT;
                p++;
            }
            else if (*p == 'D' || *p == 'd') {
                kind = OCCLUSION_KIND_DIFFRACT;
                p++;
            }
            if (*p == ':') {
                p++;
                const long r = strtol(p, &end, 10);
                if (end != p) {
                    room = r < 0 ? 0 : (r > 100 ? 100 : r);
                    p = end;
                }
            }
            if (*p == ':') {
                p++;
                int k = 0;
                for (; k < 3; k++) {
                    relay[k] = strtol(p, &end, 10);
                    if (end == p) {
                        break;
                    }
                    p = end;
                    if (k < 2) {
                        if (*p != ',') {
                            break;
                        }
                        p++;
                    }
                }
                relayValid = (k == 3 && kind == OCCLUSION_KIND_DIFFRACT) ? 1 : 0;
                /* 113 (v3): optional wall list after the relay point */
                if (*p == ':') {
                    p++;
                    wallS = occlusion_wall_strength(p, &wallN);
                }
            }
            /* skip anything unknown up to the entry separator */
            while (*p && *p != ';') {
                p++;
            }
        }
        if (kind == OCCLUSION_KIND_NONE) {
            pct = 0;
        }
        const long forgot = (cid > 0 && cid < OCCLUSION_MAX_CLIENT_ID)
            ? InterlockedCompareExchange(&g_occForgot[cid], 0, 0) : 0;
        const int blocked = forgot != 0 && occ_tick_age(forgot, nowMs) < OCCLUSION_FORGET_BLOCK_MS;
        if (cid > 0 && cid < OCCLUSION_MAX_CLIENT_ID && !blocked) {
            InterlockedIncrement(&g_occSeq[cid]); /* odd: write in progress */
            InterlockedExchange(&g_occKind[cid], kind);
            InterlockedExchange(&g_occRoom[cid], room);
            InterlockedExchange(&g_occRelay[cid][0], relay[0]);
            InterlockedExchange(&g_occRelay[cid][1], relay[1]);
            InterlockedExchange(&g_occRelay[cid][2], relay[2]);
            InterlockedExchange(&g_occRelayValid[cid], relayValid);
            InterlockedExchange(&g_occWallS[cid], wallN > 0 ? lroundf(wallS * 1000.0f) : 0); /* 113 */
            InterlockedExchange(&g_occWallN[cid], wallN);
            InterlockedExchange(&g_occPct[cid], pct);
            InterlockedExchange(&g_occTick[cid], (long)(unsigned long)nowMs);
            InterlockedIncrement(&g_occSeq[cid]); /* even: stable */
            stored++;
        }
        if (*p != ';') {
            break;
        }
        p++;
    }
    LeaveCriticalSection(&g_occWriteLock);
    return stored;
}

float occlusion_get(unsigned int clientID, unsigned long long nowMs) {
    if (clientID == 0 || clientID >= OCCLUSION_MAX_CLIENT_ID) {
        return 0.0f;
    }
    const long tick = InterlockedCompareExchange(&g_occTick[clientID], 0, 0);
    const long pct = InterlockedCompareExchange(&g_occPct[clientID], 0, 0);
    if (tick == 0 || pct <= 0) {
        return 0.0f;
    }
    /* Unsigned 32-bit difference survives the tick wrap; 112: fade after 2 s. */
    return (float)pct / 100.0f * occ_hold_scale(occ_tick_age(tick, nowMs));
}

int occlusion_get_info(unsigned int clientID, unsigned long long nowMs, OcclusionInfo* out) {
    if (!out) {
        return 0;
    }
    memset(out, 0, sizeof(*out));
    out->wallStrength = 1.0f; /* 113: neutral when nothing is stored */
    if (clientID == 0 || clientID >= OCCLUSION_MAX_CLIENT_ID) {
        return 0;
    }
    /* Seqlock read: the writer publishes the whole entry between two increments;
       a mixed read (e.g. old kind D with a new zeroed relay point) is retried. */
    long tick = 0, pct = 0, kind = 0, room = 0, relayValid = 0, r0 = 0, r1 = 0, r2 = 0, ws = 0, wn = 0;
    int stable = 0;
    for (int attempt = 0; attempt < 8 && !stable; attempt++) {
        const long seqBefore = InterlockedCompareExchange(&g_occSeq[clientID], 0, 0);
        if (seqBefore & 1) {
            continue;
        }
        tick = InterlockedCompareExchange(&g_occTick[clientID], 0, 0);
        pct = InterlockedCompareExchange(&g_occPct[clientID], 0, 0);
        kind = InterlockedCompareExchange(&g_occKind[clientID], 0, 0);
        room = InterlockedCompareExchange(&g_occRoom[clientID], 0, 0);
        relayValid = InterlockedCompareExchange(&g_occRelayValid[clientID], 0, 0);
        r0 = InterlockedCompareExchange(&g_occRelay[clientID][0], 0, 0);
        r1 = InterlockedCompareExchange(&g_occRelay[clientID][1], 0, 0);
        r2 = InterlockedCompareExchange(&g_occRelay[clientID][2], 0, 0);
        ws = InterlockedCompareExchange(&g_occWallS[clientID], 0, 0);
        wn = InterlockedCompareExchange(&g_occWallN[clientID], 0, 0);
        stable = InterlockedCompareExchange(&g_occSeq[clientID], 0, 0) == seqBefore;
    }
    if (!stable || tick == 0) {
        return 0;
    }
    /* 112: fully valid for OCCLUSION_STALE_MS, then fading out (see occlusion.h). */
    const float hold = occ_hold_scale(occ_tick_age(tick, nowMs));
    if (!(hold > 0.0f)) {
        return 0;
    }
    out->amount = (float)pct / 100.0f * hold;
    out->kind = (int)kind;
    out->room = (float)room / 100.0f * hold;
    out->wallCount = (int)wn;
    out->wallStrength = wn > 0 ? (float)ws / 1000.0f : 1.0f; /* 113: 0 is valid (door at 0 %) */
    out->relayValid = relayValid != 0;
    if (out->relayValid) {
        /* Unreal (X, Y, Z-up, cm) -> plugin (x, y-up, z, m), as in occlusion_format_probes. */
        out->relayX = (float)r0 / 100.0f;
        out->relayZ = (float)r1 / 100.0f;
        out->relayY = (float)r2 / 100.0f;
    }
    if (out->kind == OCCLUSION_KIND_NONE) {
        out->amount = 0.0f;
    }
    return 1;
}

void occlusion_apply(float occ, float strength, float* gain, float* cutoffHz) {
    if (!(occ > 0.0f) || !(strength > 0.0f) || !gain || !cutoffHz) {
        return;
    }
    if (occ > 1.0f) {
        occ = 1.0f;
    }
    /* Raising the 8.0.8 multiplier to the power "strength" scales its dB loss
       linearly; strength 1 leaves the old curve bit-identical. */
    const float base = 1.0f - occ * (1.0f - OCCLUSION_FULL_GAIN);
    *gain *= (strength == 1.0f) ? base : powf(base, strength);
    /* Exponential sweep 19 kHz -> OCCLUSION_FULL_CUTOFF (perceptually even). */
    float target = 19000.0f * powf(OCCLUSION_FULL_CUTOFF / 19000.0f, occ * strength);
    if (target < OCCLUSION_MIN_CUTOFF) {
        target = OCCLUSION_MIN_CUTOFF;
    }
    if (target < *cutoffHz) {
        *cutoffHz = target;
    }
}

/* 112: a before b in the final list order: nearer first, then lower client ID. */
static int occ_cand_nearer(const OccProbeCand* a, const OccProbeCand* b) {
    if (a->dist != b->dist) {
        return a->dist < b->dist;
    }
    return g_probeSnap[a->idx].clientID < g_probeSnap[b->idx].clientID;
}

/* 112: sort pick[from..to) (candidate indices) nearest first. */
static void occ_sort_nearest(int* pick, int from, int to) {
    for (int i = from + 1; i < to; i++) {
        const int v = pick[i];
        int j = i;
        while (j > from && occ_cand_nearer(&g_probeCand[v], &g_probeCand[pick[j - 1]])) {
            pick[j] = pick[j - 1];
            j--;
        }
        pick[j] = v;
    }
}

/* 112: best not yet taken candidate for a fill slot, -1 when none.
   mode 0: due silent players only (reserved slots), 1: any due, 2: anyone.
   Highest urgency wins, ties: nearer, then lower client ID. */
static int occ_pick_fill(int ncand, int mode) {
    int best = -1;
    for (int i = 0; i < ncand; i++) {
        const OccProbeCand* c = &g_probeCand[i];
        if (c->taken) {
            continue;
        }
        if (mode < 2 && c->urgency < 1.0f) {
            continue;
        }
        if (mode == 0 && c->cls != OCC_CLASS_SILENT) {
            continue;
        }
        if (best < 0 || c->urgency > g_probeCand[best].urgency
            || (c->urgency == g_probeCand[best].urgency && occ_cand_nearer(c, &g_probeCand[best]))) {
            best = i;
        }
    }
    return best;
}

/* 112: nearest not yet taken talking / just-talked candidate, -1 when none. */
static int occ_pick_head(int ncand) {
    int best = -1;
    for (int i = 0; i < ncand; i++) {
        const OccProbeCand* c = &g_probeCand[i];
        if (c->taken || c->cls == OCC_CLASS_SILENT) {
            continue;
        }
        if (best < 0 || occ_cand_nearer(c, &g_probeCand[best])) {
            best = i;
        }
    }
    return best;
}

int occlusion_format_probes(char* out, int outSize,
    float localX, float localY, float localZ, unsigned long long nowMs) {
    if (!out || outSize < 32) {
        return 0;
    }
    const int count = player_table_snapshot(g_probeSnap, PLAYER_TABLE_MAX_PLAYERS);

    /* 112: candidates = players the listener can hear (same formula as the
       audio: clamped voice distance + listen bonus) plus the audio exit margin,
       so a player has a value before he becomes audible. Unknown limits (no
       audio pass yet) -> the old fixed 60 m. */
    const int hearKnown = InterlockedCompareExchange(&g_hearKnown, 0, 0) != 0;
    const float hearCap = (float)InterlockedCompareExchange(&g_hearCapCm, 0, 0) / 100.0f;
    const float hearAdd = (float)InterlockedCompareExchange(&g_hearAddCm, 0, 0) / 100.0f;
    int ncand = 0;
    for (int i = 0; i < count; i++) {
        const PlayerEntry* e = &g_probeSnap[i];
        const float d = prox_distance(localX, localY, localZ, e->x, e->y, e->z);
        float range = OCCLUSION_PROBE_RANGE_M;
        if (hearKnown) {
            range = voice_distance_clamp(e->voiceDistance, hearCap) + hearAdd + OCCLUSION_HEAR_MARGIN_M;
            if (!(range <= OCCLUSION_PROBE_RANGE_MAX_M)) {
                range = OCCLUSION_PROBE_RANGE_MAX_M; /* also catches NaN */
            }
        }
        if (!(d <= range)) {
            continue;
        }
        /* Talk class from TeamSpeak's talk status and the last played voice
           block (098: a stuck "talking" flag without voice does not count). */
        const unsigned long voiceAge = talk_state_voice_age_ms(e->clientID, nowMs);
        int cls = OCC_CLASS_SILENT;
        if (voiceAge <= TALK_VOICE_HOLD_MS && talk_state_is_talking(e->clientID)) {
            cls = OCC_CLASS_TALK;
        }
        else if (voiceAge <= OCCLUSION_RECENT_TALK_MS) {
            cls = OCC_CLASS_RECENT;
        }
        const unsigned long interval = cls == OCC_CLASS_TALK ? OCCLUSION_INTERVAL_TALK_MS
            : cls == OCC_CLASS_RECENT ? OCCLUSION_INTERVAL_RECENT_MS : OCCLUSION_INTERVAL_SILENT_MS;
        /* Age of the last stored result; never probed counts as the cap. */
        const long tick = InterlockedCompareExchange(&g_occTick[e->clientID], 0, 0); /* 16-bit ID */
        unsigned long age = tick == 0 ? OCCLUSION_AGE_CAP_MS : occ_tick_age(tick, nowMs);
        if (age > OCCLUSION_AGE_CAP_MS) {
            age = OCCLUSION_AGE_CAP_MS;
        }
        OccProbeCand* c = &g_probeCand[ncand++];
        c->idx = i;
        c->dist = d;
        c->urgency = (float)age / (float)interval;
        c->cls = cls;
        c->taken = 0;
    }

    /* Up to 16 candidates: list everybody, nearest first (same as before 112).
       More: HEAD = nearest talking speakers (traced every tick, the mod gives the
       first entries its fan), then the most overdue, with a few slots kept for
       silent players so they are never starved. */
    int pick[OCCLUSION_MAX_PROBES];
    int picked = 0;
    int headCount = 0;
    if (ncand <= OCCLUSION_MAX_PROBES) {
        for (int i = 0; i < ncand; i++) {
            pick[picked++] = i;
        }
    }
    else {
        while (headCount < OCCLUSION_HEAD_SLOTS) {
            const int h = occ_pick_head(ncand);
            if (h < 0) {
                break;
            }
            g_probeCand[h].taken = 1;
            pick[picked++] = h;
            headCount++;
        }
        for (int mode = 0; mode < 3 && picked < OCCLUSION_MAX_PROBES; mode++) {
            int modePicked = 0;
            while (picked < OCCLUSION_MAX_PROBES && (mode != 0 || modePicked < OCCLUSION_SILENT_SLOTS)) {
                const int f = occ_pick_fill(ncand, mode);
                if (f < 0) {
                    break;
                }
                g_probeCand[f].taken = 1;
                pick[picked++] = f;
                modePicked++;
            }
        }
    }
    occ_sort_nearest(pick, 0, headCount);
    occ_sort_nearest(pick, headCount, picked);

    int n = snprintf(out, (size_t)outSize, "{\"ok\":true,\"probe\":\"");
    if (n <= 0 || n >= outSize) {
        return 0;
    }
    for (int k = 0; k < picked; k++) {
        const PlayerEntry* e = &g_probeSnap[g_probeCand[pick[k]].idx];
        /* Plugin is Y-up (meters); Unreal is Z-up (centimeters). */
        const int w = snprintf(out + n, (size_t)(outSize - n), "%s%u,%ld,%ld,%ld",
            k ? ";" : "", (unsigned)e->clientID,
            lroundf(e->x * 100.0f), lroundf(e->z * 100.0f), lroundf(e->y * 100.0f));
        if (w <= 0 || w >= outSize - n - 3) {
            break; /* keep room for the closing "\"}" */
        }
        n += w;
    }
    const int w = snprintf(out + n, (size_t)(outSize - n), "\"}");
    if (w <= 0 || w >= outSize - n) {
        return 0;
    }
    return n + w;
}

void occlusion_clear(void) {
    occ_write_lock(); /* no HTTP store can interleave (see g_occWriteLock) */
    for (int i = 0; i < OCCLUSION_MAX_CLIENT_ID; i++) {
        InterlockedIncrement(&g_occSeq[i]);
        InterlockedExchange(&g_occTick[i], 0);
        InterlockedExchange(&g_occPct[i], 0);
        InterlockedExchange(&g_occKind[i], 0);
        InterlockedExchange(&g_occRoom[i], 0);
        InterlockedExchange(&g_occRelayValid[i], 0);
        InterlockedExchange(&g_occWallS[i], 0);
        InterlockedExchange(&g_occWallN[i], 0);
        InterlockedIncrement(&g_occSeq[i]);
        InterlockedExchange(&g_occForgot[i], 0);
        InterlockedExchange(&g_smTick[i], 0);
        InterlockedExchange(&g_smRelayKnown[i], 0);
    }
    LeaveCriticalSection(&g_occWriteLock);
    InterlockedExchange(&g_hearKnown, 0); /* 112: next audio pass publishes them again */
}

static long occ_meters_to_cm(float meters) {
    if (!(meters > 0.0f)) {
        return 0; /* also NaN */
    }
    if (meters > 100000.0f) {
        meters = 100000.0f;
    }
    return lroundf(meters * 100.0f);
}

void occlusion_set_hear_params(float voiceCap, float listenAdd) {
    InterlockedExchange(&g_hearCapCm, occ_meters_to_cm(voiceCap));
    InterlockedExchange(&g_hearAddCm, occ_meters_to_cm(listenAdd));
    InterlockedExchange(&g_hearKnown, 1);
}

void occlusion_forget_client(unsigned int clientID, unsigned long long nowMs) {
    if (clientID == 0 || clientID >= OCCLUSION_MAX_CLIENT_ID) {
        return;
    }
    occ_write_lock(); /* single seqlock writer, as in occlusion_clear */
    InterlockedExchange(&g_occForgot[clientID], (long)(unsigned long)(nowMs ? nowMs : 1ULL));
    InterlockedIncrement(&g_occSeq[clientID]);
    InterlockedExchange(&g_occTick[clientID], 0);
    InterlockedExchange(&g_occPct[clientID], 0);
    InterlockedExchange(&g_occKind[clientID], 0);
    InterlockedExchange(&g_occRoom[clientID], 0);
    InterlockedExchange(&g_occRelayValid[clientID], 0);
    InterlockedExchange(&g_occWallS[clientID], 0);
    InterlockedExchange(&g_occWallN[clientID], 0);
    InterlockedIncrement(&g_occSeq[clientID]);
    LeaveCriticalSection(&g_occWriteLock);
    /* Smoothing state belongs to the callback thread (our caller): the next
       call for this ID jumps straight to its target instead of fading from the
       previous occupant's values. */
    InterlockedExchange(&g_smTick[clientID], 0);
    InterlockedExchange(&g_smRelayKnown[clientID], 0);
}

void occlusion_set_enabled(int enabled) {
    const long next = enabled ? 1 : 0;
    const long prev = InterlockedExchange(&g_occEnabled, next);
    if (prev && !next) {
        occlusion_clear();
    }
}

int occlusion_is_enabled(void) {
    return InterlockedCompareExchange(&g_occEnabled, 0, 0) != 0;
}

static volatile long g_occIntensityPct = OCCLUSION_INTENSITY_DEFAULT;

void occlusion_set_intensity(float percent) {
    if (!(percent > 0.0f)) {
        percent = 0.0f; /* also NaN */
    }
    if (percent > (float)OCCLUSION_INTENSITY_MAX) {
        percent = (float)OCCLUSION_INTENSITY_MAX;
    }
    InterlockedExchange(&g_occIntensityPct, lroundf(percent));
}

float occlusion_get_strength(void) {
    return (float)InterlockedCompareExchange(&g_occIntensityPct, 0, 0) / 100.0f;
}

/* ---- 072: mod parameters (forwarded as "occcfg") ---------------------------- */

static volatile long g_occMod[OCCLUSION_MOD_PARAM_COUNT] = { 80, 150, 400, 150, 300, 30, 60, 60, 70, 80, 60, 2, 3, 1 };

void occlusion_set_mod_params(const int* values) {
    for (int i = 0; i < OCCLUSION_MOD_PARAM_COUNT; i++) {
        InterlockedExchange(&g_occMod[i], values ? (long)occlusion_mod_param_clamp(i, values[i]) : occlusion_mod_param_default(i));
    }
}

int occlusion_append_cfg_json(char* out, int outSize) {
    if (!out || outSize < 32) {
        return 0;
    }
    const int len = (int)strlen(out);
    if (len < 2 || out[len - 1] != '}') {
        return 0;
    }
    char cfg[160];
    int n = snprintf(cfg, sizeof(cfg), ",\"occcfg\":\"%d", OCCLUSION_PROTOCOL_VERSION);
    for (int i = 0; i < OCCLUSION_MOD_PARAM_COUNT && n > 0 && n < (int)sizeof(cfg); i++) {
        n += snprintf(cfg + n, sizeof(cfg) - (size_t)n, ",%ld", InterlockedCompareExchange(&g_occMod[i], 0, 0));
    }
    if (n <= 0 || n >= (int)sizeof(cfg) - 3 || len - 1 + n + 3 > outSize) {
        return 0;
    }
    /* overwrite the closing brace, then close the string and the object again */
    memcpy(out + len - 1, cfg, (size_t)n);
    memcpy(out + len - 1 + n, "\"}", 3);
    return 1;
}

/* ---- 072: plugin-side sound parameters -------------------------------------- */

static volatile long g_occAttackMs = OCCLUSION_ATTACK_MS_DEFAULT;
static volatile long g_occReleaseMs = OCCLUSION_RELEASE_MS_DEFAULT;
static volatile long g_occDiffractionPct = OCCLUSION_DIFFRACTION_DEFAULT;
static volatile long g_occReverbPct = OCCLUSION_REVERB_DEFAULT;

static long occ_clamp_long(float v, long maxV) {
    if (!(v > 0.0f)) {
        return 0; /* also NaN */
    }
    return v > (float)maxV ? maxV : lroundf(v);
}

void occlusion_set_sound_params(float attackMs, float releaseMs, float diffractionPct, float reverbPct) {
    InterlockedExchange(&g_occAttackMs, occ_clamp_long(attackMs, OCCLUSION_SMOOTH_MS_MAX));
    InterlockedExchange(&g_occReleaseMs, occ_clamp_long(releaseMs, OCCLUSION_SMOOTH_MS_MAX));
    InterlockedExchange(&g_occDiffractionPct, occ_clamp_long(diffractionPct, OCCLUSION_DIFFRACTION_MAX));
    InterlockedExchange(&g_occReverbPct, occ_clamp_long(reverbPct, OCCLUSION_REVERB_MAX));
}

float occlusion_get_attack_ms(void) {
    return (float)InterlockedCompareExchange(&g_occAttackMs, 0, 0);
}

float occlusion_get_release_ms(void) {
    return (float)InterlockedCompareExchange(&g_occReleaseMs, 0, 0);
}

float occlusion_get_diffraction(void) {
    return (float)InterlockedCompareExchange(&g_occDiffractionPct, 0, 0) / 100.0f;
}

float occlusion_get_reverb(void) {
    return (float)InterlockedCompareExchange(&g_occReverbPct, 0, 0) / 100.0f;
}

/* ---- 113: wall list (v3) ------------------------------------------------------ */

static volatile long g_occDoorPct = OCCLUSION_DOOR_PCT_DEFAULT;
static volatile long g_occWallMaxPct = OCCLUSION_WALL_MAX_DEFAULT;

void occlusion_set_wall_params(float doorPct, float wallMaxPct) {
    InterlockedExchange(&g_occDoorPct, occ_clamp_long(doorPct, OCCLUSION_DOOR_PCT_MAX));
    long m = occ_clamp_long(wallMaxPct, OCCLUSION_WALL_MAX_MAX);
    if (m < OCCLUSION_WALL_MAX_MIN) {
        m = OCCLUSION_WALL_MAX_MIN;
    }
    InterlockedExchange(&g_occWallMaxPct, m);
}

/* Thickness factor: 1 up to 40 cm (every player wall), then +0.5 per doubling, max 2. */
static float occ_wall_thick_factor(long cm) {
    if (cm <= 40) {
        return 1.0f;
    }
    const float f = 1.0f + 0.5f * log2f((float)cm / 40.0f);
    return f > 2.0f ? 2.0f : f;
}

float occlusion_wall_strength(const char* text, int* count) {
    if (count) {
        *count = 0;
    }
    if (!text) {
        return 1.0f;
    }
    const float doorF = (float)InterlockedCompareExchange(&g_occDoorPct, 0, 0) / 100.0f;
    const float maxS = (float)InterlockedCompareExchange(&g_occWallMaxPct, 0, 0) / 100.0f;
    const char* p = text;
    float sum = 0.0f;
    int walls = 0;
    int token = 0; /* even = wall, odd = gap */
    while (*p && *p != ';' && walls < 8) {
        if ((token & 1) == 1 && *p == '/') {
            token++; /* empty gap ("23S//23S") counts as 0 cm */
            p++;
            continue;
        }
        if (*p < '0' || *p > '9') {
            break; /* malformed (also a sign or a blank): keep what was read so far */
        }
        char* end = NULL;
        const long v = strtol(p, &end, 10);
        if (end == p) {
            break;
        }
        p = end;
        if ((token & 1) == 0) {
            float mat = 1.0f;
            float thick = occ_wall_thick_factor(v < 0 ? 0 : v);
            switch (*p) {
            case 'W': case 'w': mat = 0.8f; p++; break;
            case 'L': case 'l': mat = 1.5f; p++; break;
            case 'D': case 'd': mat = doorF; thick = 1.0f; p++; break;
            case 'S': case 's': case 'M': case 'm': p++; break;
            default: break; /* no letter: stone */
            }
            sum += mat * thick;
            walls++;
        }
        token++;
        if (*p != '/') {
            break;
        }
        p++;
    }
    if (count) {
        *count = walls;
    }
    if (walls == 0) {
        return 1.0f;
    }
    return sum > maxS ? maxS : sum;
}

void occlusion_apply_diffraction(float amount, float strength, float* gain, float* cutoffHz) {
    if (!(amount > 0.0f) || !(strength > 0.0f) || !gain || !cutoffHz) {
        return;
    }
    float a = amount * strength;
    if (a > 3.0f) {
        a = 3.0f;
    }
    float g = 1.0f - OCCLUSION_DIFFRACT_GAIN_LOSS * a;
    if (g < OCCLUSION_FULL_GAIN) {
        g = OCCLUSION_FULL_GAIN;
    }
    *gain *= g;
    float target = 19000.0f * powf(OCCLUSION_DIFFRACT_CUTOFF / 19000.0f, a);
    if (target < OCCLUSION_DIFFRACT_MIN_CUTOFF) {
        target = OCCLUSION_DIFFRACT_MIN_CUTOFF;
    }
    if (target < *cutoffHz) {
        *cutoffHz = target;
    }
}

/* ---- 072 B1: smoothing state per client -------------------------------------
   Floats kept as their bit pattern in longs (single atomic stores). Two threads
   may compute the same client at the same time; the worst case is one lost
   smoothing step, never a torn float. */

/* Through a 32-bit integer: long is 8 bytes on 64-bit Linux (host tests), a
   float always 4 - copying sizeof(long) bytes would read past the float. */
static float occ_bits_to_float(long v) {
    const uint32_t u = (uint32_t)v;
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static long occ_float_to_bits(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return (long)(int32_t)u;
}

/* One exponential step towards target; tau = attack when moving in the
   "more muffled" direction (moreMuffled), else release. */
static float occ_step(float cur, float target, int moreMuffled, float dtMs) {
    const float tau = moreMuffled ? occlusion_get_attack_ms() : occlusion_get_release_ms();
    if (!(tau > 0.5f) || !(dtMs > 0.0f)) {
        return tau > 0.5f ? cur : target;
    }
    const float alpha = 1.0f - expf(-dtMs / tau);
    return cur + (target - cur) * alpha;
}

void occlusion_smooth(unsigned int clientID, unsigned long long nowMs, const OcclusionInfo* info,
    float targetGain, float targetCutoffHz, OcclusionSmoothed* out) {
    if (!out) {
        return;
    }
    const float targetRelayW = (info && info->kind == OCCLUSION_KIND_DIFFRACT && info->relayValid) ? 1.0f : 0.0f;
    const float targetLogCut = log2f(targetCutoffHz > 1.0f ? targetCutoffHz : 1.0f);
    out->gain = targetGain;
    out->cutoffHz = targetCutoffHz;
    const float targetRoom = info ? info->room : 0.0f;
    out->relayWeight = targetRelayW;
    out->room = targetRoom;
    out->relayKnown = 0;
    out->relayX = out->relayY = out->relayZ = 0.0f;
    if (clientID == 0 || clientID >= OCCLUSION_MAX_CLIENT_ID) {
        if (info && info->relayValid) {
            out->relayKnown = 1;
            out->relayX = info->relayX;
            out->relayY = info->relayY;
            out->relayZ = info->relayZ;
        }
        return;
    }
    const long last = InterlockedCompareExchange(&g_smTick[clientID], 0, 0);
    const unsigned long dt = (unsigned long)nowMs - (unsigned long)last;
    if (info && info->relayValid) {
        /* The relay point itself is smoothed (release time constant), so a switch
           to another opening glides instead of jumping the pan/HRTF direction. */
        float rx = info->relayX, ry = info->relayY, rz = info->relayZ;
        if (InterlockedCompareExchange(&g_smRelayKnown[clientID], 0, 0) && last != 0 && dt <= 2000UL) {
            rx = occ_step(occ_bits_to_float(InterlockedCompareExchange(&g_smRelay[clientID][0], 0, 0)), rx, 0, (float)dt);
            ry = occ_step(occ_bits_to_float(InterlockedCompareExchange(&g_smRelay[clientID][1], 0, 0)), ry, 0, (float)dt);
            rz = occ_step(occ_bits_to_float(InterlockedCompareExchange(&g_smRelay[clientID][2], 0, 0)), rz, 0, (float)dt);
        }
        InterlockedExchange(&g_smRelay[clientID][0], occ_float_to_bits(rx));
        InterlockedExchange(&g_smRelay[clientID][1], occ_float_to_bits(ry));
        InterlockedExchange(&g_smRelay[clientID][2], occ_float_to_bits(rz));
        InterlockedExchange(&g_smRelayKnown[clientID], 1);
    }
    float gain = targetGain, logCut = targetLogCut, relayW = targetRelayW, room = targetRoom;
    if (last != 0 && dt <= 2000UL) {
        const float curGain = occ_bits_to_float(InterlockedCompareExchange(&g_smGain[clientID], 0, 0));
        const float curLogCut = occ_bits_to_float(InterlockedCompareExchange(&g_smLogCut[clientID], 0, 0));
        const float curRelayW = occ_bits_to_float(InterlockedCompareExchange(&g_smRelayW[clientID], 0, 0));
        gain = occ_step(curGain, targetGain, targetGain < curGain, (float)dt);
        logCut = occ_step(curLogCut, targetLogCut, targetLogCut < curLogCut, (float)dt);
        relayW = occ_step(curRelayW, targetRelayW, targetRelayW > curRelayW, (float)dt);
        const float curRoom = occ_bits_to_float(InterlockedCompareExchange(&g_smRoom[clientID], 0, 0));
        room = occ_step(curRoom, targetRoom, targetRoom > curRoom, (float)dt);
    }
    InterlockedExchange(&g_smGain[clientID], occ_float_to_bits(gain));
    InterlockedExchange(&g_smLogCut[clientID], occ_float_to_bits(logCut));
    InterlockedExchange(&g_smRelayW[clientID], occ_float_to_bits(relayW));
    InterlockedExchange(&g_smRoom[clientID], occ_float_to_bits(room));
    InterlockedExchange(&g_smTick[clientID], (long)(unsigned long)(nowMs ? nowMs : 1ULL));

    out->gain = gain;
    out->cutoffHz = exp2f(logCut);
    out->relayWeight = relayW;
    out->room = room;
    if (InterlockedCompareExchange(&g_smRelayKnown[clientID], 0, 0)) {
        out->relayKnown = 1;
        out->relayX = occ_bits_to_float(InterlockedCompareExchange(&g_smRelay[clientID][0], 0, 0));
        out->relayY = occ_bits_to_float(InterlockedCompareExchange(&g_smRelay[clientID][1], 0, 0));
        out->relayZ = occ_bits_to_float(InterlockedCompareExchange(&g_smRelay[clientID][2], 0, 0));
    }
}
