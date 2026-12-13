/*
 * ts3_proximity_audio.c — proximity PCM path (gain/pan ramp, LPF, cave reverb)
 * plus the seqlock snapshots and TS unmute batching that feed it.
 *
 * THREAD CONTRACT (V8.3 — PCM owns its render state exclusively)
 * ------------------------------------------------------------------
 *  - The audio thread (onEditPlaybackVoiceDataEvent -> ts3_audio_process_playback)
 *    is the ONLY writer of the render arrays g_renderGain/g_renderPanL/
 *    g_renderPanR and the per-client lowpass state g_lpf. It never calls the TS
 *    API and never takes a lock; it reads target values from lock-free seqlock
 *    snapshots only.
 *  - The callback thread (invalidate/reset from disconnect, eviction, channel
 *    move, tab switch) does NOT write those render arrays anymore. To invalidate
 *    a client it publishes a neutral snapshot (as before) AND bumps that client's
 *    generation counter g_snapGeneration[id] (InterlockedIncrement). That is the
 *    only cross-thread signal about render state.
 *  - The audio thread keeps its own last-seen copy g_renderGeneration[id]
 *    (single-writer = itself, no atomics needed). At buffer start it compares the
 *    two; if the callback bumped the generation, the audio thread reinitializes
 *    the ramp/LPF for that client itself — replicating the exact state the
 *    callback used to write (gain 1.0, pan 0.7071/0.7071, LPF uninitialized) and
 *    marks the client's next rendered block as a fresh start (084: it begins AT
 *    its target instead of ramping from the stale 1.0).
 *
 *  Result: exactly one writer per array => no torn floats, no cross-thread race
 *  on client-ID reuse. See doku/aenderungen/004-pcm-besitz-generation-counter.md.
 *
 *  Review fixes (doku/aenderungen/084-review-fixes-audio.md), contract changes:
 *  - The audio thread owns MORE state now, all written by it alone: the last
 *    block tick g_lastBlockMs (talk-pause detection), the fresh-start flag
 *    g_renderFresh, the last good target g_targetCache (used when the seqlock
 *    read is BUSY), the HRTF equivalents, and ALL buffers of the cave reverb
 *    slots (the callback thread no longer memsets a slot; it only bumps the
 *    slot's acquireEpoch BEFORE it sets the owner, and the audio thread zeroes
 *    the slot when it sees a new epoch).
 *  - The audio thread never spins: the unmute hand-over is just the per-client
 *    atomic flag g_pendingUnmute[id] + counter. The callback thread scans the
 *    flags in ts3_audio_flush_unmutes (the old MP ring + push spin lock is gone).
 *  - Expired player-table entries are withdrawn by the recompute-all pass (the
 *    snapshot becomes invalid -> the PCM path mutes), see audio_snap_find_orphans.
 *
 *  HRTF (post-process stage, doku/aenderungen/062-hrtf-kopfhoerer.md):
 *  - Writers publish the listener-relative direction per client into its own
 *    seqlock g_dirSnap (same writers + g_writerLock as g_snap).
 *  - The audio thread (onEditPostProcessVoiceDataEvent ->
 *    ts3_audio_process_postprocess) is the ONLY user of g_hrtf/g_hrtfGeneration/
 *    g_hrtfActive/g_hrtfLastMs/g_dirCache. It resets a client's HRTF state itself
 *    when the generation changed, the client was not rendered in the previous
 *    block or a talk pause (> TS3_RENDER_GAP_MS) lies between two blocks.
 *  - Step-0 diagnostics: the audio thread stores channel layouts in atomics
 *    (g_diag*); only the callback thread logs them (ts3_audio_diag_flush).
 */
#include "ts/proximity/ts3_proximity_audio.h"
#include "ts/proximity/ts3_3d.h"
#include "ts/adapter/ts3_adapter.h"
#include "ts/profile/ts3_server_profile.h"
#include "core/proximity/audio_fx.h"
#include "core/proximity/audio_snap.h"
#include "core/proximity/hrtf.h"
#include "core/proximity/player_table.h"
#include "core/proximity/proximity_math.h"
#include "core/proximity/voice_cap.h"
#include "core/proximity/zone_resolve.h"
#include "core/proximity/occlusion.h"
#include "core/mod_file/pos_file.h"
#include "core/util/log.h"

#include "ts/proximity/ts3_client_limits.h"

#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define TS3_RECOMPUTE_ALL_MIN_MS 100   /* 10 Hz cap when local pos unchanged */
#define TS3_RECOMPUTE_POS_EPS_CM 5.0f  /* centimeters — movement triggers refresh */
/* Per-drain budget for the dirty-client recompute path (V8.4). Caps callback
   work per CEDRAIN so a CEPOS burst (up to PLAYER_TABLE_MAX_PLAYERS dirty at
   once) cannot spike one callback; leftovers re-wake for the next drain. */
#define TS3_RECOMPUTE_DRAIN_BUDGET 64
#define TS3_UNMUTE_REARM_MS    500
/* Must match ts3_unmute_clients_for_pcm cap (63 clients + API zero sentinel). */
#define TS3_UNMUTE_BATCH_MAX   64
/* §8 enter/exit hysteresis: a speaker becomes an audible candidate at its
   nominal hear range (enter) and is only culled again once this many meters
   beyond it (exit). Holds the previous decision inside the band so a speaker
   hovering at the boundary no longer flips compute/neutral (and mute/unmute)
   every recompute. See doku/aenderungen/036-proximity-hysterese.md. */
#define TS3_AUDIO_EXIT_MARGIN_M 10.0f /* 112: OCCLUSION_HEAR_MARGIN_M must stay equal */
#define TS3_AUDIBLE_GAIN       0.001f
#define TS3_SILENT_GAIN        0.00001f
#define TS3_CEPOS_PI           3.14159265f
#define TS3_LPF_BYPASS_HZ      19000.0f
#define TS3_SAMPLE_RATE        48000.0f

/* ---- 6.1 seqlock snapshots ------------------------------------------------ */

/* AudioSnap / AudioDirSnap + the tri-state seqlock readers live in the
   header-only core/proximity/audio_snap.h (host-tested). */
static AudioSnap g_snap[TS3_MAX_CLIENT_ID];

/* Writer-side lock (callback thread + pos watcher). Audio thread never takes it. */
static CRITICAL_SECTION g_writerLock;
static INIT_ONCE g_writerLockOnce = INIT_ONCE_STATIC_INIT;

/* Render gain per client — audio thread private (ramping state). */
static float g_renderGain[TS3_MAX_CLIENT_ID];
static float g_renderPanL[TS3_MAX_CLIENT_ID];
static float g_renderPanR[TS3_MAX_CLIENT_ID];

/* Review fix 084 #3/#6 — more audio-thread-private render knowledge:
   - g_lastBlockMs: tick of the client's last block (0 = never). A gap longer
     than TS3_RENDER_GAP_MS (TS stops calling while a client is silent) means a
     new utterance: the stale ramp/LPF/reverb memory must not be replayed.
   - g_renderFresh: 1 = the next rendered block starts AT its target gain/pan
     (set by a generation bump or a gap, cleared once a block was rendered or
     the render state was deliberately reset to silence).
   - g_targetCache(+Valid): last good snapshot values, used while the seqlock
     reader is BUSY (writer mid-publish) so a preempted writer never mutes the
     speaker or resets the render state. */
static ULONGLONG g_lastBlockMs[TS3_MAX_CLIENT_ID];
static char g_renderFresh[TS3_MAX_CLIENT_ID];
static AudioTarget g_targetCache[TS3_MAX_CLIENT_ID];
static char g_targetCacheValid[TS3_MAX_CLIENT_ID];

/* V8.3 ownership signal. The callback thread bumps g_snapGeneration[id]
   (InterlockedIncrement) instead of writing the render arrays; the audio thread
   compares it against its own g_renderGeneration[id] and reinitializes its
   ramp/LPF for that client when it changed. See the file-header thread contract. */
static volatile LONG g_snapGeneration[TS3_MAX_CLIENT_ID];  /* callback thread writes */
static LONG g_renderGeneration[TS3_MAX_CLIENT_ID];         /* audio thread only */

/* HRTF direction per client (radians, listener-relative). Own seqlock so the
   main snapshot layout stays unchanged. Written under g_writerLock. */
static AudioDirSnap g_dirSnap[TS3_MAX_CLIENT_ID];

/* HRTF render state — post-process audio thread only. One state is ~0.8 KB, so
   it is only kept for the first TS3_HRTF_MAX_CLIENT_ID client IDs (099: the other
   arrays cover the whole 16-bit range; a speaker above this ID just plays with
   TeamSpeak's own 3D pan instead of the HRTF rendering - gain and distance still
   apply). */
#define TS3_HRTF_MAX_CLIENT_ID 4096
static HrtfState g_hrtf[TS3_HRTF_MAX_CLIENT_ID];
static LONG g_hrtfGeneration[TS3_HRTF_MAX_CLIENT_ID];
static char g_hrtfActive[TS3_HRTF_MAX_CLIENT_ID];
static ULONGLONG g_hrtfLastMs[TS3_HRTF_MAX_CLIENT_ID];   /* 084 #3: talk-pause detection */
static AudioDir g_dirCache[TS3_HRTF_MAX_CLIENT_ID];      /* 084 #6: last good direction */
static char g_dirCacheValid[TS3_HRTF_MAX_CLIENT_ID];

/* Step-0 diagnostics: last seen channel layouts. Audio thread stores (atomic,
   only on change), callback thread logs in ts3_audio_diag_flush. */
static volatile LONG g_diagPlaybackChannels = 0;
static volatile LONG g_diagPostChannels = 0;
static volatile LONG g_diagPostSpeakers = 0;
static volatile LONG g_diagPostFill = 0;
/* 099: voice blocks of a client ID outside the per-client arrays (only ID 0 now)
   that were silenced in PROXIMITY mode. Audio thread counts, callback thread logs. */
static volatile LONG g_diagInvalidIdBlocks = 0;

/* Unmute bookkeeping. Flags set from any thread (the audio thread included:
   one atomic CAS + one atomic increment, no lock, no spin), consumed on the
   callback thread, which scans the flags when the counter is non-zero. */
static volatile long g_pendingUnmute[TS3_MAX_CLIENT_ID];
static volatile long g_pendingUnmuteCount = 0;
static char g_clientUnlocked[TS3_MAX_CLIENT_ID];       /* callback thread only */
static ULONGLONG g_lastUnmuteMs[TS3_MAX_CLIENT_ID];    /* callback thread only */

/* §8 hysteresis latch: 1 = this speaker is currently inside the audible range.
   Callback thread only (written from audio_recompute_all_impl via the cull test,
   cleared on invalidate/reset) — same convention as g_clientUnlocked above. */
static char g_hearInRange[TS3_MAX_CLIENT_ID];

/* Phase 4.1 — throttle full recomputes on local position polls (atomics). */
static volatile long g_lastLocalSeq = -1;
static volatile long g_lastLocalXcm = 0;
static volatile long g_lastLocalYcm = 0;
static volatile long g_lastLocalZcm = 0;
static volatile LONG64 g_lastRecomputeAllMs = 0;

/* Phase 4.2 — batched per-client recomputes from CEPOS. */
static volatile long g_recomputeDirty[TS3_MAX_CLIENT_ID];
static volatile long g_recomputeDirtyCount = 0;
static volatile long g_recomputeAllPending = 0;

static void audio_signal_unmute_flag_only(anyID clientID);

static void audio_clear_client_dirty(anyID clientID) {
    if (!ts3_client_id_valid(clientID)) {
        return;
    }
    if (InterlockedCompareExchange(&g_recomputeDirty[clientID], 0, 1) == 1) {
        InterlockedDecrement(&g_recomputeDirtyCount);
    }
}

static void audio_reconcile_dirty_count(void) {
    long actual = 0;
    for (int i = 1; i < TS3_MAX_CLIENT_ID; i++) {
        if (InterlockedCompareExchange(&g_recomputeDirty[i], 0, 0) != 0) {
            actual++;
        }
    }
    InterlockedExchange(&g_recomputeDirtyCount, actual);
}

/* ---- 8.4 playback gate ------------------------------------------------------ */

static volatile long g_audioMode = TS3_AUDIO_PASSTHROUGH;

void ts3_audio_set_mode(Ts3AudioMode mode) {
    const long previous = InterlockedExchange(&g_audioMode, (long)mode);
    if (previous != (long)mode) {
        log_write("AUDIO: mode %ld -> %d (%s)", previous, (int)mode,
            mode == TS3_AUDIO_MUTE ? "hub mute"
            : mode == TS3_AUDIO_PROXIMITY ? "proximity" : "passthrough");
    }
}

Ts3AudioMode ts3_audio_get_mode(void) {
    return (Ts3AudioMode)InterlockedCompareExchange(&g_audioMode, 0, 0);
}

/* 079 ForceSpeakersOn: a speaker whose own speakers are muted in TS is not
   heard in proximity mode. Written on the callback thread (chan_tick), read in
   the PCM hot path (one aligned LONG per client). */
static volatile LONG g_clientDeaf[TS3_MAX_CLIENT_ID];

void ts3_audio_set_client_deaf(anyID clientID, int deaf) {
    if (!ts3_client_id_valid(clientID)) {
        return;
    }
    InterlockedExchange(&g_clientDeaf[clientID], deaf ? 1 : 0);
}

void ts3_audio_clear_client_deaf(void) {
    for (int i = 0; i < TS3_MAX_CLIENT_ID; i++) {
        if (g_clientDeaf[i]) {
            InterlockedExchange(&g_clientDeaf[i], 0);
        }
    }
}

static BOOL CALLBACK writer_lock_init_once(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_writerLock);
    return TRUE;
}

static void writer_lock_ensure(void) {
    InitOnceExecuteOnce(&g_writerLockOnce, writer_lock_init_once, NULL, NULL);
}

/* Writer side (callback thread, under g_writerLock). */
static void snap_publish(anyID clientID, float gain, float panL, float panR,
    float cutoffHz, float drr, int soundproof, int reverbSlot, float reverbWet, int valid) {
    AudioTarget t;
    t.gain = gain;
    t.panL = panL;
    t.panR = panR;
    t.cutoffHz = cutoffHz;
    t.drr = drr;
    t.soundproof = soundproof;
    t.reverbSlot = reverbSlot;
    t.reverbWet = reverbWet;
    audio_snap_publish(&g_snap[clientID], &t, valid);
}

/* HRTF direction publish (writer side, under g_writerLock like snap_publish). */
static void dir_publish(anyID clientID, float azimuth, float elevation, int valid) {
    audio_dir_publish(&g_dirSnap[clientID], azimuth, elevation, valid);
}

/* Publish "no proximity influence" for one client. */
static void snap_publish_neutral(anyID clientID, int valid) {
    snap_publish(clientID, 0.0f, 0.7071f, 0.7071f, TS3_LPF_BYPASS_HZ, 1.0f, 0, -1, 0.0f, valid);
}

/* ---- 10.3/10.4 audio-thread FX state ---------------------------------------- */

/* Per-client single-pole lowpass state (small, static for all clients). The
   filter itself lives in core/proximity/audio_fx.h (host-tested). */
static AudioLpf g_lpf[TS3_MAX_CLIENT_ID];

/* Schroeder cave reverb (comb + allpass), same tuning as the old plugin; the
   DSP (CaveDsp, delay lengths, per-channel positions) lives in
   core/proximity/audio_fx.h. Fixed static pool — no malloc anywhere near the
   audio path. Slots are assigned/released on the writer side; the audio thread
   indexes them and is the ONLY thread that writes a slot's DSP buffers. */
#define CAVE_SLOTS        32
#define INDOOR_REVERB_SCALE 0.5f /* 072 B4: room 1.0 at OcclusionReverb=100 -> half the cave wet */

typedef struct CaveState {
    CaveDsp dsp;                 /* audio thread only (zeroed by it, see below) */
    volatile LONG owner;         /* clientID, 0 = free (writer side) */
    /* Review fix 084 #7: the callback thread used to memset the ~160 KB buffers
       in cave_slot_acquire while the audio thread could still be mid-buffer in
       the slot it had just lost. Now acquire only bumps acquireEpoch (BEFORE it
       sets the owner); the audio thread compares it with its private seenEpoch
       and zeroes the buffers itself when it sees a new epoch. */
    volatile LONG acquireEpoch;  /* callback thread writes */
    LONG seenEpoch;              /* audio thread only */
} CaveState;

static CaveState g_cave[CAVE_SLOTS];

/* Writer-side slot per client (guarded by g_writerLock), -1 = none. */
static short g_reverbSlotByClient[TS3_MAX_CLIENT_ID];
static int g_reverbSlotsInit = 0;

static void cave_slots_ensure_init(void) {
    if (!g_reverbSlotsInit) {
        for (int i = 0; i < TS3_MAX_CLIENT_ID; i++) {
            g_reverbSlotByClient[i] = -1;
        }
        g_reverbSlotsInit = 1;
    }
}

/* Writer side, g_writerLock held. Returns slot or -1 (pool exhausted). Does NOT
   touch the slot's DSP buffers (audio-thread-owned) — it announces a fresh
   owner through acquireEpoch instead. */
static int cave_slot_acquire(anyID clientID) {
    cave_slots_ensure_init();
    if (g_reverbSlotByClient[clientID] >= 0) {
        return g_reverbSlotByClient[clientID];
    }
    for (int i = 0; i < CAVE_SLOTS; i++) {
        if (InterlockedCompareExchange(&g_cave[i].owner, 0, 0) != 0) {
            continue;
        }
        CaveState* c = &g_cave[i];
        /* Epoch first, owner second: an audio thread that sees the new owner
           also sees the new epoch and starts from a zeroed reverb. */
        InterlockedIncrement(&c->acquireEpoch);
        if (InterlockedCompareExchange(&g_cave[i].owner, (LONG)clientID, 0) != 0) {
            continue;
        }
        g_reverbSlotByClient[clientID] = (short)i;
        return i;
    }
    return -1;
}

/* Writer side, g_writerLock held. */
static void cave_slot_release(anyID clientID) {
    cave_slots_ensure_init();
    const short slot = g_reverbSlotByClient[clientID];
    if (slot >= 0 && slot < CAVE_SLOTS) {
        InterlockedCompareExchange(&g_cave[slot].owner, 0, (LONG)clientID);
        g_reverbSlotByClient[clientID] = -1;
    }
}

/* ---- gain/pan computation (writer side) ----------------------------------- */

static float audio_zone_reference_distance(const HubSettings* hub, int localZone) {
    float ref = 1.0f;
    if (hub) {
        if (hub->audioMinDistance > 0.0f) {
            ref = hub->audioMinDistance;
        }
        if (localZone >= 0 && localZone < hub->zoneCount) {
            const float zoneRef = hub->zones[localZone].audioMinDistance;
            if (zoneRef > 0.0f) {
                ref = zoneRef;
            }
        }
    }
    if (ref < 0.1f) {
        ref = 0.1f;
    }
    return ref;
}

static int audio_local_position_changed(const PosSample* local, int localValid) {
    if (!localValid) {
        return 0;
    }
    if ((int)local->seq != (int)InterlockedCompareExchange(&g_lastLocalSeq, 0, 0)) {
        return 1;
    }
    const long xcm = (long)local->x;
    const long ycm = (long)local->y;
    const long zcm = (long)local->z;
    const long lastX = InterlockedCompareExchange(&g_lastLocalXcm, 0, 0);
    const long lastY = InterlockedCompareExchange(&g_lastLocalYcm, 0, 0);
    const long lastZ = InterlockedCompareExchange(&g_lastLocalZcm, 0, 0);
    return xcm - lastX > (long)TS3_RECOMPUTE_POS_EPS_CM
        || xcm - lastX < -(long)TS3_RECOMPUTE_POS_EPS_CM
        || ycm - lastY > (long)TS3_RECOMPUTE_POS_EPS_CM
        || ycm - lastY < -(long)TS3_RECOMPUTE_POS_EPS_CM
        || zcm - lastZ > (long)TS3_RECOMPUTE_POS_EPS_CM
        || zcm - lastZ < -(long)TS3_RECOMPUTE_POS_EPS_CM;
}

static void audio_note_local_position(const PosSample* local, int localValid) {
    if (!localValid) {
        return;
    }
    InterlockedExchange(&g_lastLocalSeq, (long)local->seq);
    InterlockedExchange(&g_lastLocalXcm, (long)local->x);
    InterlockedExchange(&g_lastLocalYcm, (long)local->y);
    InterlockedExchange(&g_lastLocalZcm, (long)local->z);
}

static int audio_local_zone(const HubSettings* hub, const PosSample* local,
    int localValid, int hubActive) {
    if (!hubActive || !localValid || hub->zoneCount <= 0) {
        return -1;
    }
    return zone_resolve(hub, (float)(local->x / 100.0), (float)(local->y / 100.0), (float)(local->z / 100.0));
}

/* Review fix 084 #8 — everything one recompute PASS needs, fetched ONCE: the
   local position, a copy of the hub profile and the profile scalars. Before,
   audio_compute_client called server_profile_get_max_volume /
   _realistic_audio / _filter_intensity (each copied the ~8 KB HubSettings) and
   player_table_get once PER CLIENT although the pass already held both. */
typedef struct AudioPass {
    PosSample local;
    int localValid;
    HubSettings hub;
    int hubActive;
    int localZone;
    float listenAdd;
    float listenRef;        /* 103/104: hub normal range the bonus LOUDNESS is measured against, 0 = unknown */
    float maxVolume;
    int realisticOn;
    float filterIntensity;  /* 0..1 */
    float voiceCap;         /* 084 #9: max legit announced voice distance, 0 = none */
} AudioPass;

/* Callback thread. */
static void audio_pass_begin(AudioPass* pass) {
    pass->localValid = pos_get_current(&pass->local);
    pass->hubActive = server_profile_get(&pass->hub);
    pass->localZone = audio_local_zone(&pass->hub, &pass->local, pass->localValid,
        pass->hubActive);
    pass->listenAdd = server_profile_get_listen_add_distance();
    pass->maxVolume = server_profile_get_max_volume();
    pass->realisticOn = server_profile_get_realistic_audio();
    pass->filterIntensity = server_profile_get_filter_intensity() / 100.0f;
    pass->voiceCap = pass->hubActive ? voice_distance_cap(&pass->hub) : 0.0f;
    pass->listenRef = pass->hubActive ? voice_listen_reference(&pass->hub) : 0.0f;
    /* 112: the occlusion probe pick (HTTP thread) uses the same hear range. */
    occlusion_set_hear_params(pass->voiceCap, pass->listenAdd);
}

/* How far a speaker can be heard: his announced voice distance (clamped to what
   an unmodified client could announce under the hub limits, 084 #9) plus the
   listener bonus - the plain sum, so the admin's "whisper 1 + bonus 4 = 5
   foundations" holds (104; 103 had shortened it for whispers). Shared by the
   cull test, the gain and the diagnostics so all agree. */
static float audio_remote_hear_range(const AudioPass* pass, const PlayerEntry* remote) {
    return voice_distance_clamp(remote->voiceDistance, pass->voiceCap) + pass->listenAdd;
}

/* Gain of one speaker by distance. Without a bonus this is the plain curve over
   his range. With a bonus the range is longer, but for a range shorter than the
   server's normal range (whisper) the extra loudness is scaled down - see
   prox_volume_listen_bonus (104). */
static float audio_remote_gain(const AudioPass* pass, const PlayerEntry* remote,
    float distance, float maxVolume) {
    const float announced = voice_distance_clamp(remote->voiceDistance, pass->voiceCap);
    return prox_volume_listen_bonus(distance, announced, pass->listenAdd,
        voice_listen_share(announced, pass->listenRef), maxVolume);
}

/* Callback thread only (updates the per-client hysteresis latch). enter =
   nominal hear range, exit = enter + TS3_AUDIO_EXIT_MARGIN_M. */
static int audio_in_hear_range(anyID clientID, const AudioPass* pass, const PlayerEntry* remote) {
    if (!pass->localValid || !remote) {
        return 1;
    }
    const float lx = (float)(pass->local.x / 100.0);
    const float ly = (float)(pass->local.y / 100.0);
    const float lz = (float)(pass->local.z / 100.0);
    const float dist = prox_distance(lx, ly, lz, remote->x, remote->y, remote->z);
    const float enterDist = audio_remote_hear_range(pass, remote);
    const float exitDist = enterDist + TS3_AUDIO_EXIT_MARGIN_M;

    const int prev = ts3_client_id_valid(clientID) ? g_hearInRange[clientID] : 0;
    const int inRange = prox_hysteresis_in_range(dist, enterDist, exitDist, prev);
    if (ts3_client_id_valid(clientID)) {
        g_hearInRange[clientID] = (char)inRange;
    }
    return inRange;
}

typedef struct AudioPublishParams {
    float gain;
    float panL;
    float panR;
    float cutoffHz;
    float drr;
    int soundproof;
    int reverbZone;
    int reverbSlot;
    float reverbWet;     /* echo strength: CaveReverb/100 in a cave zone, room factor indoors, 0 off */
    int valid;
    int neutral;
    float azimuth;     /* HRTF direction, radians (listener-relative) */
    float elevation;
    int dirValid;
} AudioPublishParams;

/* 072 C1: last OCC-DBG log line per client (writer side; a lost update only
   means one extra or one missing debug line). */
static unsigned long long g_occDebugTick[TS3_MAX_CLIENT_ID];

static float audio_lerp_realistic(float bypass, float target, float intensity) {
    return bypass + (target - bypass) * intensity;
}

/* ---- 099 diagnostics: requests (any thread) --------------------------------- */

/* A snapshot (see audio_diag_write_snapshot) is written by the callback thread at
   its next drain. Who asks: the user (Plugins > Conan Exiles menu), the stale-
   audible warning below, or the server's anti-flood refusing plugin commands. */
enum { DIAG_SNAP_NONE = 0, DIAG_SNAP_MENU = 1, DIAG_SNAP_STALE = 2, DIAG_SNAP_FLOOD = 3 };
static volatile LONG g_diagSnapRequest = DIAG_SNAP_NONE;
static volatile LONG g_diagSnapMenuDone = 0;
static volatile LONG g_diagFloodErrors = 0;

static void audio_diag_request(LONG reason) {
    if (reason == DIAG_SNAP_MENU) {
        InterlockedExchange(&g_diagSnapRequest, reason);                        /* the user asked: wins */
    }
    else {
        InterlockedCompareExchange(&g_diagSnapRequest, reason, DIAG_SNAP_NONE); /* never replace a pending one */
    }
    ts3_request_wakeup();
}

void ts3_audio_request_diag_snapshot(void) {
    audio_diag_request(DIAG_SNAP_MENU);
}

void ts3_audio_note_flood(void) {
    InterlockedIncrement(&g_diagFloodErrors);
    audio_diag_request(DIAG_SNAP_FLOOD);
}

int ts3_audio_take_menu_snapshot_done(void) {
    return InterlockedExchange(&g_diagSnapMenuDone, 0) != 0;
}

/* 099: evidence for "heard louder than expected" reports (callback thread only).
   - Warning (always on, once per 30 s per speaker): a speaker is audible although
     his last CEPOS is older than TS3_STALE_WARN_MS. His keepalive comes every
     second, so the plugin commands are getting lost (server anti-flood, packet
     loss) or his position source stalled - and the gain below is computed from the
     old position / voice distance.
   - DebugMode line (once per 5 s per speaker): every input of the gain. */
#define TS3_STALE_WARN_MS 5000ULL
static ULONGLONG g_staleLogMs[TS3_MAX_CLIENT_ID];
static ULONGLONG g_gainDbgMs[TS3_MAX_CLIENT_ID];

static void audio_log_audible(const AudioPass* pass, const PlayerEntry* remote,
    float distance, float hearRange, float gain) {
    const anyID cid = remote->clientID;
    if (gain <= 0.05f || !ts3_client_id_valid(cid)) {
        return;
    }
    const ULONGLONG nowMs = GetTickCount64();
    const ULONGLONG ageMs = nowMs > remote->lastUpdateMs ? nowMs - remote->lastUpdateMs : 0ULL;
    if (ageMs > TS3_STALE_WARN_MS && nowMs - g_staleLogMs[cid] >= 30000ULL) {
        g_staleLogMs[cid] = nowMs;
        log_write("AUDIO: client %u is audible (gain %.2f at %.1f m, range %.1f m) but his last position is %.1f s old - CEPOS keepalive missing",
            (unsigned)cid, gain, distance, hearRange, (double)ageMs / 1000.0);
        audio_diag_request(DIAG_SNAP_STALE); /* write everybody's inputs next to it */
    }
    if (nowMs - g_gainDbgMs[cid] >= 5000ULL) {
        g_gainDbgMs[cid] = nowMs;
        log_debug("AUDIO-DBG cid=%u dist=%.1f m announced=%.1f m cap=%.1f listenAdd=%.1f (ref %.1f) -> range=%.1f gain=%.2f age=%.1f s",
            (unsigned)cid, distance, remote->voiceDistance, pass->voiceCap, pass->listenAdd, pass->listenRef,
            hearRange, gain, (double)ageMs / 1000.0);
    }
}

/* Phase 4.3 — math outside lock; cave slots + publish under g_writerLock.
   `remote` is the player-table entry the caller already holds (084 #8). */
static void audio_compute_client(const AudioPass* pass, const PlayerEntry* remote,
    AudioPublishParams* out) {
    const anyID clientID = remote->clientID;
    const PosSample* local = &pass->local;
    const int localValid = pass->localValid;
    const HubSettings* hub = pass->hubActive ? &pass->hub : NULL;
    const int localZone = pass->localZone;

    memset(out, 0, sizeof(*out));
    out->cutoffHz = TS3_LPF_BYPASS_HZ;
    out->drr = 1.0f;
    out->reverbSlot = -1;
    out->reverbWet = 0.0f;
    out->panL = 0.7071f;
    out->panR = 0.7071f;

    if (!localValid) {
        out->neutral = 1;
        out->valid = 0;
        return;
    }

    const float lx = (float)(local->x / 100.0);
    const float ly = (float)(local->y / 100.0);
    const float lz = (float)(local->z / 100.0);
    const float distance = prox_distance(lx, ly, lz, remote->x, remote->y, remote->z);

    int soundproof = 0;
    int reverbZone = 0;
    float cutoffHz = TS3_LPF_BYPASS_HZ;
    float drr = 1.0f;
    int remoteZone = -1;

    if (hub && hub->zoneCount > 0) {
        remoteZone = zone_resolve(hub, remote->x, remote->y, remote->z);
        soundproof = zone_soundproof_muted(hub, localZone, remoteZone);
        reverbZone = !soundproof && zone_reverb_active(hub, localZone, remoteZone);
    }

    float maxVolume = pass->maxVolume;
    if (hub && localZone >= 0 && localZone < hub->zoneCount
        && hub->zones[localZone].audioMaxVolume > 0.0f) {
        maxVolume = hub->zones[localZone].audioMaxVolume;
    }
    const float hearRange = audio_remote_hear_range(pass, remote);
    float gain = soundproof ? 0.0f
        : audio_remote_gain(pass, remote, distance, maxVolume);

    const float yawRad = (float)(local->yaw * TS3_CEPOS_PI / 180.0);
    const float dirX = -cosf(yawRad);
    const float dirY = sinf((float)(-local->yawY * TS3_CEPOS_PI / 180.0));
    const float dirZ = -sinf(yawRad);
    const float toRemoteX = remote->x - lx;
    const float toRemoteY = remote->y - ly;
    const float toRemoteZ = remote->z - lz;

    /* HRTF direction from the raw Unreal yaw/pitch (not the TS-3D dir above). */
    out->dirValid = hrtf_listener_angles((float)local->yaw, (float)local->yawY,
        toRemoteX, toRemoteY, toRemoteZ, &out->azimuth, &out->elevation);

    const int realisticOn = pass->realisticOn;
    const float filterIntensity = pass->filterIntensity;
    const int realisticActive = realisticOn && filterIntensity > 0.001f && !soundproof;

    if (realisticActive) {
        const float refDist = audio_zone_reference_distance(hub, localZone);
        const float rawCutoff = prox_lowpass_cutoff_hz(distance);
        const float rawDrr = prox_direct_reverb_ratio(distance, refDist);
        const float frontBack = prox_front_back_dot3d(dirX, dirY, dirZ,
            toRemoteX, toRemoteY, toRemoteZ);
        ProxRearPsycho rear;
        prox_rear_psychoacoustics(frontBack, &rear);

        const float targetCutoff = rawCutoff * rear.cutoffMul;
        cutoffHz = audio_lerp_realistic(TS3_LPF_BYPASS_HZ, targetCutoff, filterIntensity);

        const float targetDrr = rawDrr * rear.drrMul;
        drr = 1.0f - (1.0f - targetDrr) * filterIntensity;

        const float directionVolume = audio_lerp_realistic(1.0f, rear.directionVolume,
            filterIntensity);
        gain *= directionVolume;
    }
    else if (reverbZone) {
        /* Cave character is LPF + Schroeder wet. Do not apply DRR to gain or
           drr — prox_direct_reverb_ratio hits ~0.05 at a few meters and would
           crush others via gain or prox_apply_diffuse_samples. */
        cutoffHz = prox_lowpass_cutoff_hz(distance);
    }

    /* Occlusion (061/064/069, v2 072): mod-reported blocking, only when the root
       channel enables it (EnableOcclusion=True). Kind T = through a wall
       (OcclusionIntensity curve), kind D = around a corner (OcclusionDiffraction
       curve, direction from the relay point). Both smoothed over time (B1). */
    float srcX = toRemoteX, srcY = toRemoteY, srcZ = toRemoteZ;
    float indoorWet = 0.0f; /* 072 B4 */
    if (!soundproof && occlusion_is_enabled()) {
        const unsigned long long nowMs = GetTickCount64();
        OcclusionInfo oi;
        occlusion_get_info(clientID, nowMs, &oi);
        float occGain = 1.0f, occCut = TS3_LPF_BYPASS_HZ;
        if (oi.kind == OCCLUSION_KIND_TRANSMIT) {
            /* 113: several walls / thick walls / doors scale the strength; one
               ordinary wall or no wall data = factor 1 (same sound as before). */
            occlusion_apply(oi.amount, occlusion_get_strength() * oi.wallStrength, &occGain, &occCut);
        }
        else if (oi.kind == OCCLUSION_KIND_DIFFRACT) {
            occlusion_apply_diffraction(oi.amount, occlusion_get_diffraction(), &occGain, &occCut);
        }
        OcclusionSmoothed sm;
        occlusion_smooth(clientID, nowMs, &oi, occGain, occCut, &sm);
        gain *= sm.gain;
        indoorWet = sm.room * occlusion_get_reverb() * INDOOR_REVERB_SCALE;
        if (sm.cutoffHz < cutoffHz) {
            cutoffHz = sm.cutoffHz;
        }
        /* B3: the voice comes from the opening - blend the direction towards the relay point. */
        if (sm.relayKnown && sm.relayWeight > 0.001f) {
            const float rx = sm.relayX - lx, ry = sm.relayY - ly, rz = sm.relayZ - lz;
            const float rl = sqrtf(rx * rx + ry * ry + rz * rz);
            const float tl = sqrtf(srcX * srcX + srcY * srcY + srcZ * srcZ);
            if (rl > 0.01f && tl > 0.01f) {
                const float w = sm.relayWeight > 1.0f ? 1.0f : sm.relayWeight;
                srcX = (srcX / tl) * (1.0f - w) + (rx / rl) * w;
                srcY = (srcY / tl) * (1.0f - w) + (ry / rl) * w;
                srcZ = (srcZ / tl) * (1.0f - w) + (rz / rl) * w;
                out->dirValid = hrtf_listener_angles((float)local->yaw, (float)local->yawY,
                    srcX, srcY, srcZ, &out->azimuth, &out->elevation);
            }
        }
        /* C1: with DebugMode (plugin.cfg) one line per speaker and second. */
        if (nowMs - g_occDebugTick[clientID] >= 1000ULL) { /* anyID < TS3_MAX_CLIENT_ID (099) */
            g_occDebugTick[clientID] = nowMs;
            if (oi.kind != OCCLUSION_KIND_NONE || sm.gain < 0.999f || oi.room > 0.0f) {
                log_debug("OCC-DBG cid=%u kind=%d amount=%.2f room=%.2f walls=%d wallS=%.2f -> gain=%.2f cutoff=%.0f relayW=%.2f",
                    (unsigned)clientID, oi.kind, oi.amount, oi.room, oi.wallCount, oi.wallStrength,
                    sm.gain, sm.cutoffHz, sm.relayWeight);
            }
        }
    }

    float panL, panR;
    /* Mumble "TRUE stereo" (~4090) — light spatial pan; always in proximity mode.
       RealisticAudio owns LPF/diffuse blend; reverb zones add LPF + cave only. */
    prox_binaural_stereo_gains(dirX, dirY, dirZ,
        srcX, srcY, srcZ, &panL, &panR);

    out->gain = gain;
    out->panL = panL;
    out->panR = panR;
    out->cutoffHz = cutoffHz;
    out->drr = drr;
    out->soundproof = soundproof;
    out->reverbZone = reverbZone;
    /* 095: the echo inside a Reverb=True zone follows the root key CaveReverb (percent,
       default 70). Outside a zone the room factor from the mod decides (indoorWet,
       OcclusionReverb): natural caves echo, the mod reports built rooms as 0. */
    const float caveWet = (reverbZone && hub) ? hub->caveReverb / 100.0f : 0.0f;
    out->reverbWet = reverbZone ? caveWet : indoorWet;
    out->valid = 1;
    out->neutral = 0;
    audio_log_audible(pass, remote, distance, hearRange, gain);

    if (gain > TS3_AUDIBLE_GAIN) {
        audio_signal_unmute_flag_only(clientID);
    }
}

/* 099: highest client ID that ever got a snapshot (under g_writerLock). The
   expiry sweep only scans up to it instead of the whole 16-bit ID range. */
static int g_snapHighWater = 0;

/* Caller must hold g_writerLock. */
static void audio_publish_client(anyID clientID, const AudioPublishParams* params) {
    if ((int)clientID > g_snapHighWater) {
        g_snapHighWater = (int)clientID;
    }
    if (params->neutral || !params->valid) {
        cave_slot_release(clientID);
        snap_publish_neutral(clientID, params->valid);
        dir_publish(clientID, 0.0f, 0.0f, 0);
        return;
    }
    dir_publish(clientID, params->azimuth, params->elevation, params->dirValid);

    int reverbSlot = -1;
    if (params->reverbWet > 0.01f) { /* 095: CaveReverb=0 needs no echo slot */
        reverbSlot = cave_slot_acquire(clientID);
    }
    else {
        cave_slot_release(clientID);
    }

    snap_publish(clientID, params->gain, params->panL, params->panR,
        params->cutoffHz, params->drr, params->soundproof, reverbSlot, params->reverbWet, params->valid);
}

/* Neutral + INVALID params: the PCM path mutes the speaker (no position data). */
static void audio_params_invalid(AudioPublishParams* params) {
    memset(params, 0, sizeof(*params));
    params->neutral = 1;
    params->valid = 0;
}

/* Compute (or withdraw) and publish ONE client whose table entry the caller
   already holds. Same §8 enter/exit gate as audio_recompute_all_impl — CEPOS
   dirty drains must not republish (and unmute) speakers the full pass would
   keep culled. Callback thread. */
static void audio_recompute_entry(const AudioPass* pass, const PlayerEntry* remote) {
    const anyID clientID = (anyID)remote->clientID;
    AudioPublishParams params;
    if (!audio_in_hear_range(clientID, pass, remote)) {
        audio_params_invalid(&params);
    }
    else {
        audio_compute_client(pass, remote, &params);
    }

    EnterCriticalSection(&g_writerLock);
    audio_publish_client(clientID, &params);
    LeaveCriticalSection(&g_writerLock);
}

static void audio_recompute_client_impl(anyID clientID) {
    if (!ts3_client_id_valid(clientID)) {
        return;
    }
    writer_lock_ensure();

    AudioPass pass;
    audio_pass_begin(&pass);

    PlayerEntry remote;
    if (!player_table_get(clientID, &remote)) {
        AudioPublishParams params;
        audio_params_invalid(&params);
        EnterCriticalSection(&g_writerLock);
        audio_publish_client(clientID, &params);
        LeaveCriticalSection(&g_writerLock);
        return;
    }
    audio_recompute_entry(&pass, &remote);
}

static void audio_recompute_all_impl(void) {
    writer_lock_ensure();

    /* Claim the pending flag BEFORE reading any inputs. A request that arrives
       while this recompute is running re-sets the flag and wakes CEDRAIN again,
       so its (possibly newer) inputs get a fresh pass instead of being wiped
       by a clear at the end (lost-update race found in the V8.3 review). */
    InterlockedExchange(&g_recomputeAllPending, 0);

    AudioPass pass;
    audio_pass_begin(&pass);

    PlayerEntry players[PLAYER_TABLE_MAX_PLAYERS];
    const int count = player_table_snapshot(players, PLAYER_TABLE_MAX_PLAYERS);

    AudioPublishParams batch[PLAYER_TABLE_MAX_PLAYERS];
    anyID batchIds[PLAYER_TABLE_MAX_PLAYERS];
    int batchCount = 0;
    /* 084 #2: which client IDs are part of the fresh player snapshot. */
    unsigned char fresh[TS3_MAX_CLIENT_ID];
    memset(fresh, 0, sizeof(fresh));

    for (int i = 0; i < count; i++) {
        const anyID cid = (anyID)players[i].clientID;
        if (!ts3_client_id_valid(players[i].clientID)) {
            continue;
        }
        fresh[cid] = 1;
        AudioPublishParams* params = &batch[batchCount];
        if (!audio_in_hear_range(cid, &pass, &players[i])) {
            audio_params_invalid(params);
        }
        else {
            audio_compute_client(&pass, &players[i], params);
        }
        batchIds[batchCount] = cid;
        batchCount++;
        audio_clear_client_dirty(cid);
    }
    audio_reconcile_dirty_count();

    /* 084 #2: entries that expired in the player table (PLAYER_TABLE_STALE_MS
       without CEPOS: peer crashed / quit but stays in the ingame channel) are
       silently dropped by player_table_snapshot — without this sweep their
       snapshot stayed valid with the last gain/pan forever, although the PCM
       path promises "expired -> mute". Withdraw them: the same invalid neutral
       snapshot a client without any CEPOS has (PCM path: buffer zeroed). */
    unsigned short expired[PLAYER_TABLE_MAX_PLAYERS];
    int expiredCount = 0;

    EnterCriticalSection(&g_writerLock);
    for (int i = 0; i < batchCount; i++) {
        audio_publish_client(batchIds[i], &batch[i]);
    }
    expiredCount = audio_snap_find_orphans(g_snap, fresh, g_snapHighWater + 1,
        expired, PLAYER_TABLE_MAX_PLAYERS);
    for (int i = 0; i < expiredCount; i++) {
        AudioPublishParams params;
        audio_params_invalid(&params);
        audio_publish_client((anyID)expired[i], &params);
        g_hearInRange[expired[i]] = 0; /* §8 latch: back out of range */
    }
    LeaveCriticalSection(&g_writerLock);

    for (int i = 0; i < expiredCount; i++) {
        log_debug("AUDIO: client %u has no fresh position anymore -> muted",
            (unsigned)expired[i]);
    }

    if (InterlockedCompareExchange(&g_pendingUnmuteCount, 0, 0) > 0) {
        ts3_request_wakeup();
    }
}

void ts3_audio_recompute_client(anyID clientID) {
    audio_recompute_client_impl(clientID);
}

void ts3_audio_recompute_all_force(void) {
    const ULONGLONG now = GetTickCount64();
    InterlockedExchange64(&g_lastRecomputeAllMs, (LONG64)now);
    {
        PosSample local;
        if (pos_get_current(&local)) {
            audio_note_local_position(&local, 1);
        }
    }
    audio_recompute_all_impl();
}

void ts3_audio_recompute_all(void) {
    ts3_audio_recompute_all_force();
}

void ts3_audio_request_recompute_all(void) {
    InterlockedExchange(&g_recomputeAllPending, 1);
    ts3_request_wakeup();
}

void ts3_audio_on_local_position_update(void) {
    PosSample local;
    const int localValid = pos_get_current(&local);
    const ULONGLONG now = GetTickCount64();
    const int moved = audio_local_position_changed(&local, localValid);
    const ULONGLONG lastMs = (ULONGLONG)InterlockedCompareExchange64(
        &g_lastRecomputeAllMs, 0, 0);

    if (!moved && (now - lastMs) < TS3_RECOMPUTE_ALL_MIN_MS) {
        return;
    }

    if (moved) {
        audio_note_local_position(&local, localValid);
    }
    InterlockedExchange64(&g_lastRecomputeAllMs, (LONG64)now);
    InterlockedExchange(&g_recomputeAllPending, 1);
    ts3_request_wakeup();
}

void ts3_audio_mark_client_dirty(anyID clientID) {
    if (!ts3_client_id_valid(clientID)) {
        return;
    }
    if (InterlockedCompareExchange(&g_recomputeDirty[clientID], 1, 0) == 0) {
        InterlockedIncrement(&g_recomputeDirtyCount);
    }
    ts3_request_wakeup();
}

int ts3_audio_has_pending_recompute(void) {
    return InterlockedCompareExchange(&g_recomputeAllPending, 0, 0) != 0
        || InterlockedCompareExchange(&g_recomputeDirtyCount, 0, 0) > 0;
}

void ts3_audio_flush_recomputes(void) {
    if (!ts3_thread_is_callback() || !ts3_is_connected()) {
        return;
    }

    if (InterlockedCompareExchange(&g_recomputeAllPending, 0, 0)) {
        audio_recompute_all_impl();
        return;
    }

    const long dirtyCount = InterlockedCompareExchange(&g_recomputeDirtyCount, 0, 0);
    if (dirtyCount <= 0) {
        return;
    }

    if (dirtyCount >= 32) {
        static ULONGLONG s_lastDirtyLog = 0;
        const ULONGLONG nowMs = GetTickCount64();
        if (nowMs - s_lastDirtyLog >= 10000) {
            s_lastDirtyLog = nowMs;
            log_write("AUDIO: recompute backlog %ld dirty client(s)", dirtyCount);
        }
    }

    writer_lock_ensure();
    PlayerEntry players[PLAYER_TABLE_MAX_PLAYERS];
    const int count = player_table_snapshot(players, PLAYER_TABLE_MAX_PLAYERS);
    AudioPass pass;       /* 084 #8: hub/position fetched once per drain, not per client */
    int passReady = 0;
    int processed = 0;
    for (int i = 0; i < count; i++) {
        const anyID cid = (anyID)players[i].clientID;
        if (!ts3_client_id_valid(players[i].clientID)) {
            continue;
        }
        if (processed >= TS3_RECOMPUTE_DRAIN_BUDGET) {
            break; /* budget spent — finish the rest on the next drain */
        }
        if (InterlockedCompareExchange(&g_recomputeDirty[cid], 0, 1) == 1) {
            InterlockedDecrement(&g_recomputeDirtyCount);
            if (!passReady) {
                audio_pass_begin(&pass);
                passReady = 1;
            }
            audio_recompute_entry(&pass, &players[i]); /* entry from the snapshot, no 2nd lookup */
            processed++;
        }
    }
    audio_reconcile_dirty_count();

    /* Leftover dirty clients (budget or a request that arrived mid-drain):
       re-wake so CEDRAIN runs again for the remainder. */
    if (InterlockedCompareExchange(&g_recomputeDirtyCount, 0, 0) > 0) {
        ts3_request_wakeup();
    }
}

/* ---- 10.3 lowpass + 10.4 cave reverb (audio thread, no locks, no allocations) -- */

/* The lowpass filter and the reverb DSP live in core/proximity/audio_fx.h
   (audio_lpf_apply, cave_dsp_process_sample): host-tested, bit-identical sound. */

static void audio_apply_cave(short* samples, int sampleCount, int channels,
    CaveState* rev, LONG expectedOwner, float wetScale, int freshStart) {
    /* Owner checked up front — mid-buffer abort left dry/wet mix and caused
       clicks. The epoch is read BETWEEN two owner checks: if the owner is still
       us afterwards, the epoch belongs to our acquire (or a newer acquire of
       ours), so a slot that was just re-handed to another client is never
       reset under (or inherited by) the wrong speaker. */
    if (InterlockedCompareExchange(&rev->owner, 0, 0) != expectedOwner) {
        return;
    }
    const LONG epoch = InterlockedCompareExchange(&rev->acquireEpoch, 0, 0);
    if (InterlockedCompareExchange(&rev->owner, 0, 0) != expectedOwner) {
        return;
    }
    /* 084 #7: the audio thread alone writes the buffers — zero them when the
       slot has a new owner (epoch changed) and 084 #3: when this block starts a
       new utterance (talk pause / generation bump), so the previous utterance's
       reverb tail is not replayed. */
    if (freshStart || epoch != rev->seenEpoch) {
        cave_dsp_reset(&rev->dsp);
        rev->seenEpoch = epoch;
    }
    /* 072 B4: cave = 1.0 (unchanged mix); indoor rooms scale the wet part down. */
    if (!(wetScale > 0.0f)) {
        wetScale = 0.0f;
    }
    if (wetScale > 1.5f) {
        wetScale = 1.5f;
    }
    const float dryGain = 1.0f - (1.0f - CAVE_DRY_GAIN) * (wetScale > 1.0f ? 1.0f : wetScale);
    const float wetGain = CAVE_WET_GAIN * wetScale;
    if (channels >= 2) {
        for (int s = 0; s < sampleCount; s++) {
            const int li = s * channels;
            const int ri = li + 1;
            const float inL = (float)samples[li];
            const float inR = (float)samples[ri];
            float wetL, wetR;
            cave_dsp_process_sample(&rev->dsp, inL, inR, &wetL, &wetR);
            samples[li] = audio_fx_clamp_sample(inL * dryGain + wetL * wetGain);
            samples[ri] = audio_fx_clamp_sample(inR * dryGain + wetR * wetGain);
        }
    }
    else {
        for (int s = 0; s < sampleCount; s++) {
            const float in = (float)samples[s];
            float wetL, wetR;
            cave_dsp_process_sample(&rev->dsp, in, in, &wetL, &wetR);
            samples[s] = audio_fx_clamp_sample(
                in * dryGain + (wetL + wetR) * 0.5f * wetGain);
        }
    }
}

/* ---- 6.2 PCM hot path (audio thread) --------------------------------------- */

static void audio_zero_block(short* samples, int sampleCount, int channels) {
    memset(samples, 0, (size_t)sampleCount * (size_t)channels * sizeof(short));
}

void ts3_audio_process_playback(anyID clientID, short* samples, int sampleCount, int channels) {
    if (!samples || sampleCount <= 0 || channels <= 0) {
        return;
    }
    if (!ts3_client_id_valid(clientID)) {
        /* 084 #10 / 099: an ID outside the per-client arrays (only 0 since the cap
           is 65536) has no snapshot and no render state, so it can never be
           distance-attenuated. PASSTHROUGH leaves the voice alone (not ingame). In
           hub MUTE and in PROXIMITY mode it must be silent: failing open here played
           such a speaker at full volume for everybody in the ingame channel. */
        const long idMode = InterlockedCompareExchange(&g_audioMode, 0, 0);
        if (idMode == TS3_AUDIO_MUTE || idMode == TS3_AUDIO_PROXIMITY) {
            audio_zero_block(samples, sampleCount, channels);
            InterlockedIncrement(&g_diagInvalidIdBlocks);
        }
        return;
    }
    if (g_diagPlaybackChannels != channels) {
        InterlockedExchange(&g_diagPlaybackChannels, channels); /* step-0 diag */
    }

    /* 084 #3: talk-pause detection. TS stops calling us while a client is silent,
       so after a gap the ramp / lowpass / reverb memory is stale. The tick is
       audio-thread private (GetTickCount64 is lock-free). */
    const ULONGLONG nowMs = GetTickCount64();
    const int gap = render_gap_exceeded(g_lastBlockMs[clientID], nowMs, TS3_RENDER_GAP_MS);
    g_lastBlockMs[clientID] = nowMs;

    /* V8.3 PCM-owns-its-state: if the callback thread signaled invalidation
       (client left / evicted / moved away / reset) since our last buffer, we
       reinitialize the ramp + LPF ourselves — the exact state the callback used
       to write (gain 1.0, neutral pan, LPF uninitialized). Reading the volatile
       LONG generation is a single aligned read (InterlockedCompareExchange with
       a no-op compare); the last-seen copy is audio-thread-private.
       084 #3: the 1.0 start is only the PASSTHROUGH/continuity value now. A
       rendered PROXIMITY block after a bump starts AT its target (freshStart),
       otherwise a far speaker's first 10-20 ms leaked at near full volume. */
    const LONG curGen = InterlockedCompareExchange(&g_snapGeneration[clientID], 0, 0);
    if (render_state_needs_reinit(g_renderGeneration[clientID], curGen)) {
        g_renderGain[clientID] = 1.0f;
        g_renderPanL[clientID] = 0.7071f;
        g_renderPanR[clientID] = 0.7071f;
        g_lpf[clientID].initialized = 0;
        g_renderGeneration[clientID] = curGen;
        g_targetCacheValid[clientID] = 0;   /* may belong to the previous occupant */
        g_renderFresh[clientID] = 1;
    }
    if (gap) {
        g_lpf[clientID].initialized = 0;    /* seed from the first sample of the utterance */
        g_targetCacheValid[clientID] = 0;
        g_renderFresh[clientID] = 1;
    }

    const long mode = InterlockedCompareExchange(&g_audioMode, 0, 0);
    if (mode == TS3_AUDIO_PASSTHROUGH) {
        /* The block really plays at gain 1.0, so a later PASSTHROUGH -> PROXIMITY
           switch in the middle of an utterance ramps from 1.0 (continuity). */
        g_renderGain[clientID] = 1.0f;
        g_renderFresh[clientID] = 0;
        return;
    }
    if (mode == TS3_AUDIO_MUTE) {
        /* Hub: hard mute — zero the buffer so nothing is audible. */
        audio_zero_block(samples, sampleCount, channels);
        g_renderGain[clientID] = 0.0f;
        g_renderFresh[clientID] = 0;
        return;
    }

    /* 079: speakers muted in TS while ForceSpeakersOn -> nobody hears him. */
    if (InterlockedCompareExchange(&g_clientDeaf[clientID], 0, 0)) {
        audio_zero_block(samples, sampleCount, channels);
        g_renderGain[clientID] = 0.0f;
        g_lpf[clientID].initialized = 0;
        g_renderFresh[clientID] = 0;
        return;
    }

    AudioTarget tgt;
    const AudioSnapRead rd = audio_snap_read(&g_snap[clientID], &tgt);
    if (rd == AUDIO_SNAP_BUSY) {
        /* 084 #6: the writer is mid-publish (preempted). That is NOT "no data":
           keep rendering with the last good target and leave the render state
           alone. Without a usable cache (first block / after a reset) there is
           nothing trustworthy — silence this one block, state untouched. */
        if (!g_targetCacheValid[clientID]) {
            audio_zero_block(samples, sampleCount, channels);
            return;
        }
        tgt = g_targetCache[clientID];
    }
    else if (rd == AUDIO_SNAP_INVALID) {
        /* Ingame proximity mode but no position data for this speaker (no
           CEPOS yet / expired) — mute instead of leaking full-volume voice
           that should be distance-attenuated. The next CEPOS packet
           publishes a snapshot and unmutes. */
        g_targetCacheValid[clientID] = 0;
        audio_zero_block(samples, sampleCount, channels);
        g_renderGain[clientID] = 0.0f;
        g_lpf[clientID].initialized = 0;
        g_renderFresh[clientID] = 0;
        return;
    }
    else {
        g_targetCache[clientID] = tgt;
        g_targetCacheValid[clientID] = 1;
    }

    const float target = tgt.gain;
    const float panL = tgt.panL;
    const float panR = tgt.panR;
    const float cutoffHz = tgt.cutoffHz;
    const float drr = tgt.drr;
    const int soundproof = tgt.soundproof;
    const int reverbSlot = tgt.reverbSlot;
    const float reverbWet = tgt.reverbWet;
    const int freshStart = g_renderFresh[clientID];

    /* 10.2 soundproof: hard silence, no ramp, no ghost tail. */
    if (soundproof) {
        audio_zero_block(samples, sampleCount, channels);
        g_renderGain[clientID] = 0.0f;
        g_lpf[clientID].initialized = 0;
        g_renderFresh[clientID] = 0;
        return;
    }

    /* Fully silent: skip FX; ramp handles the tail (no hard cut at audible threshold).
       A fresh start has no tail to ramp from — it is silent from the first sample. */
    if (target <= TS3_SILENT_GAIN && (freshStart || g_renderGain[clientID] <= TS3_SILENT_GAIN)) {
        audio_zero_block(samples, sampleCount, channels);
        g_renderGain[clientID] = 0.0f;
        g_renderPanL[clientID] = 0.7071f;
        g_renderPanR[clientID] = 0.7071f;
        g_lpf[clientID].initialized = 0;
        g_renderFresh[clientID] = 0;
        return;
    }

    /* 10.3 distance lowpass (reverb zones or realistic open-world path). */
    if (cutoffHz < TS3_LPF_BYPASS_HZ) {
        audio_lpf_apply(samples, sampleCount, channels, cutoffHz, TS3_SAMPLE_RATE,
            &g_lpf[clientID]);
    }
    else {
        g_lpf[clientID].initialized = 0;
    }

    /* Realistic path: diffuse/DRR mix before gain (Mumble order). */
    if (drr < 0.99f) {
        prox_apply_diffuse_samples(samples, sampleCount, channels, drr);
    }

    /* 10.4 cave reverb — only while this client still owns the slot. */
    if (reverbSlot >= 0 && reverbSlot < CAVE_SLOTS) {
        CaveState* rev = &g_cave[reverbSlot];
        const LONG owner = InterlockedCompareExchange(&rev->owner, 0, 0);
        if (owner == (LONG)clientID) {
            audio_apply_cave(samples, sampleCount, channels, rev, owner, reverbWet,
                freshStart);
        }
    }

    if (target > TS3_AUDIBLE_GAIN) {
        audio_signal_unmute_flag_only(clientID);
    }

    /* 6.5 click-free ramp: spread gain + pan across this buffer. A fresh start
       (new utterance / generation bump) begins at the target instead. */
    float current = render_ramp_start(freshStart, g_renderGain[clientID], target);
    const float step = (target - current) / (float)sampleCount;
    float panLCur = render_ramp_start(freshStart, g_renderPanL[clientID], panL);
    float panRCur = render_ramp_start(freshStart, g_renderPanR[clientID], panR);
    const float panStepL = (panL - panLCur) / (float)sampleCount;
    const float panStepR = (panR - panRCur) / (float)sampleCount;

    if (channels == 1) {
        for (int i = 0; i < sampleCount; i++) {
            current += step;
            float v = samples[i] * current;
            if (v > 32767.0f) v = 32767.0f;
            if (v < -32768.0f) v = -32768.0f;
            samples[i] = (short)v;
        }
    }
    else {
        for (int i = 0; i < sampleCount; i++) {
            current += step;
            panLCur += panStepL;
            panRCur += panStepR;
            short* frame = samples + (size_t)i * channels;
            float vl = frame[0] * current * panLCur;
            float vr = frame[1] * current * panRCur;
            if (vl > 32767.0f) vl = 32767.0f;
            if (vl < -32768.0f) vl = -32768.0f;
            if (vr > 32767.0f) vr = 32767.0f;
            if (vr < -32768.0f) vr = -32768.0f;
            frame[0] = (short)vl;
            frame[1] = (short)vr;
            /* Extra channels (>2) get the plain gain. */
            for (int c = 2; c < channels; c++) {
                float v = frame[c] * current;
                if (v > 32767.0f) v = 32767.0f;
                if (v < -32768.0f) v = -32768.0f;
                frame[c] = (short)v;
            }
        }
    }
    g_renderGain[clientID] = target;
    g_renderPanL[clientID] = panL;
    g_renderPanR[clientID] = panR;
    g_renderFresh[clientID] = 0;
}

/* ---- 6.2b HRTF post-process (audio thread) ---------------------------------- */

/* Index of the channel whose speaker matches `mask`, or -1. */
static int audio_find_speaker(const unsigned int* speakers, int channels, unsigned int mask) {
    for (int i = 0; i < channels; i++) {
        if (speakers[i] & mask) {
            return i;
        }
    }
    return -1;
}

void ts3_audio_process_postprocess(anyID clientID, short* samples, int sampleCount,
    int channels, const unsigned int* channelSpeakerArray, unsigned int* channelFillMask) {
    if (!samples || sampleCount <= 0 || channels <= 0 || !channelSpeakerArray
        || !channelFillMask || !ts3_client_id_valid(clientID)) {
        return;
    }

    /* Step-0 diag: remember the layout TS hands us after its own 3D stage. */
    LONG speakers = 0;
    for (int i = 0; i < channels && i < 32; i++) {
        speakers |= (LONG)channelSpeakerArray[i];
    }
    if (g_diagPostChannels != channels) {
        InterlockedExchange(&g_diagPostChannels, channels);
    }
    if (g_diagPostSpeakers != speakers) {
        InterlockedExchange(&g_diagPostSpeakers, speakers);
    }
    if (g_diagPostFill != (LONG)*channelFillMask) {
        InterlockedExchange(&g_diagPostFill, (LONG)*channelFillMask);
    }

    /* 099: no HRTF state above TS3_HRTF_MAX_CLIENT_ID (TS 3D pan plays instead). */
    if (clientID >= TS3_HRTF_MAX_CLIENT_ID) {
        return;
    }

    /* Headphones / stereo only: HRTF is a two-ear rendering. 4.0/5.1 keep TS 3D. */
    if (!server_profile_get_hrtf_enabled() || channels != 2
        || InterlockedCompareExchange(&g_audioMode, 0, 0) != TS3_AUDIO_PROXIMITY) {
        g_hrtfActive[clientID] = 0;
        return;
    }
    const int li = audio_find_speaker(channelSpeakerArray, channels,
        SPEAKER_FRONT_LEFT | SPEAKER_HEADPHONES_LEFT);
    const int ri = audio_find_speaker(channelSpeakerArray, channels,
        SPEAKER_FRONT_RIGHT | SPEAKER_HEADPHONES_RIGHT);
    const unsigned int pairMask = (li >= 0 && ri >= 0) ? ((1u << li) | (1u << ri)) : 0u;
    if (li < 0 || ri < 0 || li == ri || (*channelFillMask & pairMask) == 0) {
        g_hrtfActive[clientID] = 0;
        return;
    }

    /* 084 #3: a pause in rendering (TS stops calling while the client is silent)
       leaves the HRTF history stale — detect it by the block tick, like g_lpf. */
    const ULONGLONG nowMs = GetTickCount64();
    const int gap = render_gap_exceeded(g_hrtfLastMs[clientID], nowMs, TS3_RENDER_GAP_MS);
    const LONG curGen = InterlockedCompareExchange(&g_snapGeneration[clientID], 0, 0);
    if (gap || g_hrtfGeneration[clientID] != curGen) {
        g_dirCacheValid[clientID] = 0;      /* may belong to an earlier utterance / occupant */
    }

    AudioDir dir;
    const AudioSnapRead rd = audio_dir_read(&g_dirSnap[clientID], &dir);
    if (rd == AUDIO_SNAP_INVALID) {
        g_dirCacheValid[clientID] = 0;
        g_hrtfActive[clientID] = 0;
        return;
    }
    if (rd == AUDIO_SNAP_BUSY) {
        /* 084 #6: the writer is mid-publish. Keep the last good direction and
           leave the HRTF state alone; without one, skip HRTF for this block
           (TS 3D pan plays) instead of tearing the state down. */
        if (!g_dirCacheValid[clientID]) {
            return;
        }
        dir = g_dirCache[clientID];
    }
    else {
        g_dirCache[clientID] = dir;
        g_dirCacheValid[clientID] = 1;
    }
    const float azimuth = dir.azimuth;
    const float elevation = dir.elevation;

    /* Own the state like g_lpf: reset after invalidation, a pause in rendering
       or a talk pause. */
    if (!g_hrtfActive[clientID] || g_hrtfGeneration[clientID] != curGen || gap) {
        hrtf_reset(&g_hrtf[clientID]);
        g_hrtfGeneration[clientID] = curGen;
    }
    g_hrtfActive[clientID] = 1;
    g_hrtfLastMs[clientID] = nowMs;

    /* TS already applied its own 3D pan here; the helper folds it back to mono,
       renders both ears and keeps the block loudness (distance gain). */
    hrtf_process_interleaved_s16(&g_hrtf[clientID], samples, sampleCount, channels,
        li, ri, TS3_SAMPLE_RATE, azimuth, elevation);
    *channelFillMask |= pairMask;
}

/* ---- 099 diagnostics: always written to plugin.log, no DebugMode needed -------- */

#define TS3_DIAG_STAT_MS        30000ULL   /* AUDIO-STAT line interval */
#define TS3_DIAG_AUTO_MIN_MS    120000ULL  /* automatic snapshots at most every 2 minutes */
#define TS3_DIAG_SNAP_MAX_LINES 48
#define TS3_DIAG_AUDIBLE_GAIN   0.05f

static const char* audio_diag_mode_text(long mode) {
    return mode == TS3_AUDIO_PROXIMITY ? "proximity" : mode == TS3_AUDIO_MUTE ? "hub-mute" : "passthrough";
}

/* One block with the inputs of every known speaker: the numbers the gain was
   computed from. Callback thread. */
static void audio_diag_write_snapshot(LONG reason) {
    static const char* const reasonText[] = { "?", "menu", "stale-audible", "flood" };
    AudioPass pass;
    audio_pass_begin(&pass);
    PlayerEntry players[PLAYER_TABLE_MAX_PLAYERS];
    const int count = player_table_snapshot(players, PLAYER_TABLE_MAX_PLAYERS);
    /* 104: range = announced + listenAdd. listenRef = the range below which a
       speaker gets only his share of the bonus LOUDNESS (gain), not of the range. */
    log_write("AUDIO-SNAP[%s]: mode=%s localPos=%s hub=%s zone=%d listenAdd=%.1f m maxVolume=%.2f cap=%.1f m speakers=%d listenRef=%.1f m",
        reasonText[reason >= 0 && reason <= DIAG_SNAP_FLOOD ? reason : 0],
        audio_diag_mode_text(InterlockedCompareExchange(&g_audioMode, 0, 0)),
        pass.localValid ? "ok" : "none", pass.hubActive ? "yes" : "no", pass.localZone,
        pass.listenAdd, pass.maxVolume, pass.voiceCap, count, pass.listenRef);

    const ULONGLONG nowMs = GetTickCount64();
    const float lx = (float)(pass.local.x / 100.0);
    const float ly = (float)(pass.local.y / 100.0);
    const float lz = (float)(pass.local.z / 100.0);
    for (int i = 0; i < count && i < TS3_DIAG_SNAP_MAX_LINES; i++) {
        const PlayerEntry* p = &players[i];
        const float dist = pass.localValid ? prox_distance(lx, ly, lz, p->x, p->y, p->z) : -1.0f;
        AudioTarget tgt;
        memset(&tgt, 0, sizeof(tgt));
        const int have = ts3_client_id_valid(p->clientID)
            && audio_snap_read(&g_snap[p->clientID], &tgt) == AUDIO_SNAP_OK;
        char gainText[16];
        if (have) {
            snprintf(gainText, sizeof(gainText), "%.2f", tgt.gain);
        }
        else {
            snprintf(gainText, sizeof(gainText), "muted");
        }
        const ULONGLONG ageMs = nowMs > p->lastUpdateMs ? nowMs - p->lastUpdateMs : 0ULL;
        log_write("AUDIO-SNAP:   cid=%u '%s' dist=%.1f m announced=%.1f m range=%.1f m gain=%s age=%.1f s%s",
            (unsigned)p->clientID, p->name, dist, p->voiceDistance,
            audio_remote_hear_range(&pass, p), gainText, (double)ageMs / 1000.0,
            (have && tgt.soundproof) ? " soundproof" : "");
    }
    if (count > TS3_DIAG_SNAP_MAX_LINES) {
        log_write("AUDIO-SNAP:   (+%d more not listed)", count - TS3_DIAG_SNAP_MAX_LINES);
    }
}

/* Every TS3_DIAG_STAT_MS while peers are known in the ingame channel: how many
   positions arrived, how many speakers are audible and how old their data is,
   how often the server refused plugin commands. Callback thread. */
static void audio_diag_stat(ULONGLONG nowMs) {
    static ULONGLONG lastMs = 0;
    static unsigned long lastPuts = 0;
    static LONG lastFloods = 0;

    const unsigned long puts = player_table_put_count();
    const LONG floods = InterlockedCompareExchange(&g_diagFloodErrors, 0, 0);
    if (lastMs == 0) {
        lastMs = nowMs;
        lastPuts = puts;
        lastFloods = floods;
        return;
    }
    if (nowMs - lastMs < TS3_DIAG_STAT_MS) {
        return;
    }
    const double secs = (double)(nowMs - lastMs) / 1000.0;
    const unsigned long rx = puts - lastPuts;
    const LONG fl = floods - lastFloods;
    lastMs = nowMs;
    lastPuts = puts;
    lastFloods = floods;

    if (InterlockedCompareExchange(&g_audioMode, 0, 0) != TS3_AUDIO_PROXIMITY) {
        return;
    }
    PlayerEntry players[PLAYER_TABLE_MAX_PLAYERS];
    const int count = player_table_snapshot(players, PLAYER_TABLE_MAX_PLAYERS);
    if (count <= 0) {
        return;
    }
    int audible = 0;
    ULONGLONG audibleMaxAge = 0, tableMaxAge = 0;
    for (int i = 0; i < count; i++) {
        const ULONGLONG ageMs = nowMs > players[i].lastUpdateMs ? nowMs - players[i].lastUpdateMs : 0ULL;
        if (ageMs > tableMaxAge) {
            tableMaxAge = ageMs;
        }
        AudioTarget tgt;
        memset(&tgt, 0, sizeof(tgt));
        if (ts3_client_id_valid(players[i].clientID)
            && audio_snap_read(&g_snap[players[i].clientID], &tgt) == AUDIO_SNAP_OK
            && tgt.gain > TS3_DIAG_AUDIBLE_GAIN) {
            audible++;
            if (ageMs > audibleMaxAge) {
                audibleMaxAge = ageMs;
            }
        }
    }
    PosSample localPos;
    log_write("AUDIO-STAT: %.0f s | cepos_rx=%lu (%.1f/s) speakers=%d audible=%d oldest_audible=%.1f s oldest_entry=%.1f s | flood_errors=%ld | localPos=%s",
        secs, rx, (double)rx / secs, count, audible, (double)audibleMaxAge / 1000.0,
        (double)tableMaxAge / 1000.0, (long)fl, pos_get_current(&localPos) ? "ok" : "none");
}

/* Callback thread: log the step-0 channel layouts once per change. */
void ts3_audio_diag_flush(void) {
    /* 099: requested snapshot + periodic status line. */
    const ULONGLONG diagNow = GetTickCount64();
    const LONG snapReason = InterlockedExchange(&g_diagSnapRequest, DIAG_SNAP_NONE);
    if (snapReason != DIAG_SNAP_NONE) {
        static ULONGLONG lastAutoSnapMs = 0;
        if (snapReason == DIAG_SNAP_MENU || lastAutoSnapMs == 0
            || diagNow - lastAutoSnapMs >= TS3_DIAG_AUTO_MIN_MS) {
            if (snapReason != DIAG_SNAP_MENU) {
                lastAutoSnapMs = diagNow;
            }
            audio_diag_write_snapshot(snapReason);
            if (snapReason == DIAG_SNAP_MENU) {
                InterlockedExchange(&g_diagSnapMenuDone, 1);
            }
        }
    }
    audio_diag_stat(diagNow);

    /* 099: voice of a client ID without per-client state was silenced (audio thread
       counts). First time at once, then at most once per minute. */
    static LONG lastInvalid = 0;
    static ULONGLONG lastInvalidLogMs = 0;
    const LONG invalidBlocks = InterlockedCompareExchange(&g_diagInvalidIdBlocks, 0, 0);
    if (invalidBlocks != lastInvalid) {
        const ULONGLONG nowMs = GetTickCount64();
        if (lastInvalid == 0 || nowMs - lastInvalidLogMs >= 60000ULL) {
            log_write("AUDIO: %ld voice blocks of a client ID without state were silenced (ID 0 / out of range)",
                (long)(invalidBlocks - lastInvalid));
            lastInvalidLogMs = nowMs;
            lastInvalid = invalidBlocks;
        }
    }

    static LONG lastPlayback = -1;
    static LONG lastPost = -1;
    static LONG lastSpeakers = -1;
    const LONG playback = InterlockedCompareExchange(&g_diagPlaybackChannels, 0, 0);
    const LONG post = InterlockedCompareExchange(&g_diagPostChannels, 0, 0);
    const LONG speakers = InterlockedCompareExchange(&g_diagPostSpeakers, 0, 0);
    if (playback == lastPlayback && post == lastPost && speakers == lastSpeakers) {
        return;
    }
    lastPlayback = playback;
    lastPost = post;
    lastSpeakers = speakers;
    log_write("AUDIO-DIAG: playback channels=%ld | postprocess channels=%ld speakers=0x%lX fill=0x%lX | hrtf=%d",
        (long)playback, (long)post, (unsigned long)speakers,
        (unsigned long)InterlockedCompareExchange(&g_diagPostFill, 0, 0), server_profile_get_hrtf_enabled());
}

/* ---- 6.3 unmute signal ------------------------------------------------------ */

/* Flag only — no wakeup. Safe on the audio thread (no TS API, no locks, no
   spinning): one atomic CAS on the client's flag and one atomic increment.
   084 #1: there is no hand-over ring any more. It needed a producer spin lock
   because the audio thread AND the callback thread pushed into it; the audio
   thread could spin on a lock the (preemptable) callback thread held. Now the
   callback thread finds the flagged clients itself by scanning the flags in
   ts3_audio_flush_unmutes. */
static void audio_signal_unmute_flag_only(anyID clientID) {
    if (InterlockedCompareExchange(&g_pendingUnmute[clientID], 1, 0) == 0) {
        InterlockedIncrement(&g_pendingUnmuteCount);
    }
}

void ts3_audio_signal_unmute(anyID clientID) {
    if (!ts3_client_id_valid(clientID)) {
        return;
    }
    if (InterlockedCompareExchange(&g_pendingUnmute[clientID], 1, 0) == 0) {
        InterlockedIncrement(&g_pendingUnmuteCount);
        /* Wakeup sends a plugin command — never do that from the audio thread.
           Audio-thread callers use the flag-only path above. */
        ts3_request_wakeup();
    }
}

/* ---- 6.4 batch flush (callback thread) -------------------------------------- */

void ts3_audio_flush_unmutes(void) {
    if (!ts3_thread_is_callback() || !ts3_is_connected()) {
        return;
    }
    if (InterlockedCompareExchange(&g_pendingUnmuteCount, 0, 0) <= 0) {
        return;
    }

    {
        const long pending = InterlockedCompareExchange(&g_pendingUnmuteCount, 0, 0);
        if (pending >= 32) {
            static ULONGLONG s_lastBacklogLog = 0;
            const ULONGLONG nowMs = GetTickCount64();
            if (nowMs - s_lastBacklogLog >= 10000) {
                s_lastBacklogLog = nowMs;
                log_write("AUDIO: unmute backlog %ld pending", pending);
            }
        }
    }

    const ULONGLONG now = GetTickCount64();
    anyID batch[TS3_UNMUTE_BATCH_MAX];
    int batchCount = 0;

    /* Find the flagged clients by scanning the per-client flags (4095 aligned
       volatile reads — microseconds, only while the counter is non-zero). A
       client still inside the re-arm window is skipped without taking a batch
       slot, so a full batch can never starve the others. */
    for (int id = 1; id < TS3_MAX_CLIENT_ID && batchCount < TS3_UNMUTE_BATCH_MAX - 1; id++) {
        if (g_pendingUnmute[id] == 0) {
            continue; /* a flag set right now is simply found by the next flush */
        }
        if (g_clientUnlocked[id] && now - g_lastUnmuteMs[id] < TS3_UNMUTE_REARM_MS) {
            continue;
        }
        batch[batchCount++] = (anyID)id;
    }

    if (batchCount == 0) {
        if (ts3_audio_has_pending_unmutes()) {
            ts3_request_wakeup();
        }
        return;
    }

    const int unmuted = ts3_unmute_clients_for_pcm(batch, batchCount);
    if (unmuted <= 0) {
        if (ts3_audio_has_pending_unmutes()) {
            ts3_request_wakeup();
        }
        return; /* pending flags stay set; next flush retries */
    }

    int newlyUnmuted = 0;
    for (int i = 0; i < unmuted; i++) {
        const anyID id = batch[i];
        if (!g_clientUnlocked[id]) {
            newlyUnmuted++;
        }
        if (InterlockedCompareExchange(&g_pendingUnmute[id], 0, 1) == 1) {
            InterlockedDecrement(&g_pendingUnmuteCount);
        }
        g_clientUnlocked[id] = 1;
        g_lastUnmuteMs[id] = now;
    }
    if (newlyUnmuted > 0) {
        log_debug("AUDIO: unmuted %d client(s)", newlyUnmuted);
    }
    if (ts3_audio_has_pending_unmutes()) {
        ts3_request_wakeup();
    }
}

int ts3_audio_has_pending_unmutes(void) {
    return InterlockedCompareExchange(&g_pendingUnmuteCount, 0, 0) > 0;
}

/* ---- cleanup ----------------------------------------------------------------- */

void ts3_audio_invalidate_client(anyID clientID) {
    if (!ts3_client_id_valid(clientID)) {
        return;
    }
    writer_lock_ensure();
    EnterCriticalSection(&g_writerLock);
    cave_slot_release(clientID);
    snap_publish_neutral(clientID, 0);
    dir_publish(clientID, 0.0f, 0.0f, 0);
    LeaveCriticalSection(&g_writerLock);

    if (InterlockedCompareExchange(&g_pendingUnmute[clientID], 0, 1) == 1) {
        InterlockedDecrement(&g_pendingUnmuteCount);
    }
    g_clientUnlocked[clientID] = 0;
    g_lastUnmuteMs[clientID] = 0;
    g_hearInRange[clientID] = 0; /* §8 latch: a fresh/reused ID starts out of range */
    /* Render ramp + LPF are audio-thread-owned. Signal invalidation via the
       generation counter; the audio thread resets the ramp/LPF itself on its
       next buffer for this ID (same values this used to write directly). */
    InterlockedIncrement(&g_snapGeneration[clientID]);
    audio_clear_client_dirty(clientID);
    ts3d_invalidate_client(clientID);
    occlusion_forget_client(clientID, GetTickCount64()); /* 112: a reused ID must not inherit the old wall value */
}

int ts3_proximity_audio_soundproof_muted(unsigned int clientID) {
    if (!ts3_client_id_valid(clientID)) {
        return 0;
    }
    AudioTarget t;
    /* INVALID and BUSY both mean "no stable soundproof verdict" -> 0 (as before). */
    if (audio_snap_read(&g_snap[clientID], &t) != AUDIO_SNAP_OK) {
        return 0;
    }
    return t.soundproof ? 1 : 0;
}

static int audio_client_has_reset_state(anyID clientID) {
    if (!ts3_client_id_valid(clientID)) {
        return 0;
    }
    if (g_snap[clientID].valid) {
        return 1;
    }
    cave_slots_ensure_init();
    if (g_reverbSlotByClient[clientID] >= 0) {
        return 1;
    }
    if (InterlockedCompareExchange(&g_pendingUnmute[clientID], 0, 0) != 0) {
        return 1;
    }
    if (InterlockedCompareExchange(&g_recomputeDirty[clientID], 0, 0) != 0) {
        return 1;
    }
    return 0;
}

void ts3_audio_reset(void) {
    cave_slots_ensure_init();
    for (int i = 1; i < TS3_MAX_CLIENT_ID; i++) {
        if (audio_client_has_reset_state((anyID)i)) {
            ts3_audio_invalidate_client((anyID)i);
        }
    }
    /* Cave slots can outlive g_reverbSlotByClient if a race cleared the map. */
    for (int s = 0; s < CAVE_SLOTS; s++) {
        const LONG owner = InterlockedCompareExchange(&g_cave[s].owner, 0, 0);
        if (owner > 0 && ts3_client_id_valid((anyID)owner)
            && g_reverbSlotByClient[owner] < 0) {
            ts3_audio_invalidate_client((anyID)owner);
        }
    }
    /* Reconcile any flags invalidate missed (counter/flag drift). */
    for (int i = 1; i < TS3_MAX_CLIENT_ID; i++) {
        InterlockedExchange(&g_pendingUnmute[i], 0);
    }
    InterlockedExchange(&g_pendingUnmuteCount, 0);
    memset(g_hearInRange, 0, sizeof(g_hearInRange)); /* §8 latch: all out of range */
    InterlockedExchange(&g_recomputeDirtyCount, 0);
    InterlockedExchange(&g_recomputeAllPending, 0);
    InterlockedExchange(&g_lastLocalSeq, -1);
    InterlockedExchange64(&g_lastRecomputeAllMs, 0);
    /* Ramp/pan/LPF state lives on the audio thread. Bump every client's
       generation counter so the next PCM buffer for any (possibly reused) ID
       reinitializes its own ramp/LPF — even if no callback ran for it and even
       if its snapshot was already invalid (the reused-ID leak the old full
       plain-write sweep guarded against). This replaces that O(TS3_MAX_CLIENT_ID)
       write loop with one atomic per ID; it never touches the render arrays, so
       there is no race with the audio thread. The O(active) invalidate scan
       above (Phase 5.2) is unchanged. Render state is only ever consumed by the
       audio thread, so bumping the generation is sufficient: a NEW connection
       reusing an ID cannot inherit stale gain/pan/LPF. */
    for (int i = 1; i < TS3_MAX_CLIENT_ID; i++) {
        InterlockedIncrement(&g_snapGeneration[i]);
    }
}
