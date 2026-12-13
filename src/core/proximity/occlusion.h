#ifndef CORE_PROXIMITY_OCCLUSION_H
#define CORE_PROXIMITY_OCCLUSION_H

/*
 * PROTOTYPE (branch test/occlusion-prototype) — wall / foundation occlusion
 * reported by the game mod. Feasibility test only, not a finished feature.
 * See doku/aenderungen/061-occlusion-machbarkeit.md.
 *
 * Round trip over the existing HTTP bridge (port 52734):
 *   1. Mod POSTs its position and appends  "OCC=<cid>:<pct>;<cid>:<pct>"
 *      (pct = 0..100, 0 = free line of sight, 100 = fully blocked).
 *      An empty "OCC=" opts in without values.
 *   2. Only for opted-in requests the plugin answers with probe points:
 *        {"ok":true,"probe":"<cid>,<ueX>,<ueY>,<ueZ>;..."}
 *      (Unreal axes, centimeters, nearest players first). The mod line-traces
 *      from its own head to every probe and reports the result in the next
 *      POST. The mod never needs to know which pawn belongs to which TS client.
 *
 * Thread contract:
 *   - occlusion_store_from_text / occlusion_format_probes: HTTP listener
 *     thread only (format uses a module-static snapshot buffer).
 *   - occlusion_forget_client / occlusion_set_hear_params: TS callback thread
 *     (112). Writers (store, clear, forget) share one writer lock.
 *   - occlusion_get: any thread (single atomic reads, no lock).
 *   - occlusion_apply: pure function.
 *   Never calls the TS API, never takes a lock held by the audio thread.
 */

#define OCCLUSION_MAX_CLIENT_ID 65536  /* mirrors TS3_MAX_CLIENT_ID (core must not include ts/) */
/* 112: a value is fully valid for OCCLUSION_STALE_MS, then fades out linearly
   until OCCLUSION_HOLD_END_MS (amount and room scaled down), then counts as
   "no occlusion". 2 s because silent speakers are only re-probed about once a
   second (rotation below); the fade bridges short hitches of the game. */
#define OCCLUSION_STALE_MS      2000
#define OCCLUSION_HOLD_END_MS   5000
#define OCCLUSION_MAX_PROBES    16     /* probes per reply (reply buffer 640 B, mod ray budget) */
#define OCCLUSION_PROBE_RANGE_M 60.0f  /* fallback range while the hear range is unknown */
/* 112: probe selection for big crowds (100+ players). Candidates are players the
   listener can hear: clamped voice distance + listen bonus + margin (= the audio
   exit hysteresis), capped at OCCLUSION_PROBE_RANGE_MAX_M. Of the 16 slots the
   first OCCLUSION_HEAD_SLOTS go to the nearest talking speakers (traced every
   tick, fan in the mod); the rest rotate by "most overdue first", with
   OCCLUSION_SILENT_SLOTS kept for silent players. */
#define OCCLUSION_HEAR_MARGIN_M     10.0f /* keep equal to TS3_AUDIO_EXIT_MARGIN_M (ts3_proximity_audio.c) */
#define OCCLUSION_PROBE_RANGE_MAX_M 100.0f
#define OCCLUSION_HEAD_SLOTS        4
#define OCCLUSION_SILENT_SLOTS      2
#define OCCLUSION_RECENT_TALK_MS    2000  /* voice played this recently = "just talked" */
#define OCCLUSION_INTERVAL_TALK_MS   100  /* wanted refresh age per class */
#define OCCLUSION_INTERVAL_RECENT_MS 250
#define OCCLUSION_INTERVAL_SILENT_MS 1000
#define OCCLUSION_AGE_CAP_MS        5000  /* never probed counts as this old */
#define OCCLUSION_FULL_GAIN     0.25f  /* gain multiplier at 100 % (~ -12 dB) */
#define OCCLUSION_FULL_CUTOFF   900.0f /* lowpass cutoff (Hz) at 100 % */
#define OCCLUSION_MIN_CUTOFF    250.0f /* lowest cutoff, also with OcclusionIntensity > 100 */
#define OCCLUSION_INTENSITY_DEFAULT 100 /* [GLOBAL] OcclusionIntensity, percent (069) */
#define OCCLUSION_INTENSITY_MAX     300

/* Parse "OCC=<cid>:<pct>;..." out of a POST body and store the values.
   Also reads the v2 entries "<cid>:<pct>:<kind>:<room>:<x>,<y>,<z>" (072):
   kind N/T/D, room 0..100, relay point in Unreal centimeters (kind D only).
   v1 entries count as kind T (N when pct is 0) with room 0.
   113 (v3): an optional wall list may follow the relay point:
     ":<wall>[/<gap>/<wall>]..."  wall = <thickness cm><material letter>, gap = air in cm
     letters: S stone/other, W wood, M metal, L landscape, D door; thickness 999 = 2 m or more.
   It only changes how strong a kind-T value sounds (occlusion_wall_strength). Plugins
   since 8.0.11 skip unknown tails, so old plugins ignore it.
   Returns the number of stored entries, -1 when the body has no "OCC=" key. */
int occlusion_store_from_text(const char* body, unsigned long long nowMs);

/* Occlusion 0..1 for a client; 0 when unknown or out of range; fades out
   between OCCLUSION_STALE_MS and OCCLUSION_HOLD_END_MS (112). */
float occlusion_get(unsigned int clientID, unsigned long long nowMs);

/* ---- v2 (072) ------------------------------------------------------------ */
#define OCCLUSION_PROTOCOL_VERSION 3 /* 113: v3 = wall list + OccWalls/OccSplit in occcfg */
#define OCCLUSION_KIND_NONE      0  /* free line of sight */
#define OCCLUSION_KIND_TRANSMIT  1  /* through a wall */
#define OCCLUSION_KIND_DIFFRACT  2  /* around a corner / through an opening */

typedef struct OcclusionInfo {
    float amount;      /* 0..1 */
    int kind;          /* OCCLUSION_KIND_* */
    float room;        /* 0..1 how enclosed listener/speaker are (reverb, B4) */
    int relayValid;    /* 1 for kind DIFFRACT with a relay point */
    float relayX, relayY, relayZ; /* relay point, plugin coordinates (meters, Y-up) */
    float wallStrength; /* 113: multiplier for the kind-T curve, 1 = one ordinary wall / no wall data */
    int wallCount;      /* 113: walls the mod measured, 0 = no wall data */
} OcclusionInfo;

/* 113: strength multiplier from a v3 wall list (text after the ':' that starts it,
   up to ';' or the end). One ordinary wall (stone, up to 40 cm) = exactly 1, so
   a single wall sounds like before. Per wall: material factor (S/M 1, W 0.8,
   L 1.5, D = OcclusionDoorPct) x thickness factor (1 up to 40 cm, then +0.5 per
   doubling, at most 2; doors ignore thickness). Walls add up; the sum is capped
   at OcclusionWallMax / 100. No valid wall -> 1 and *count = 0. Pure apart from
   reading the two root-channel values. */
float occlusion_wall_strength(const char* text, int* count);
#define OCCLUSION_DOOR_PCT_DEFAULT  60
#define OCCLUSION_DOOR_PCT_MAX      100
#define OCCLUSION_WALL_MAX_DEFAULT  250 /* percent: 2.5 walls = about -30 dB at full occlusion */
#define OCCLUSION_WALL_MAX_MAX      400
#define OCCLUSION_WALL_MAX_MIN      100 /* never weaker than one wall */
void occlusion_set_wall_params(float doorPct, float wallMaxPct);

/* Everything stored for a client. Stale or unknown -> zeroed (kind NONE).
   Returns 1 when fresh values exist. Any thread (single atomic reads). */
int occlusion_get_info(unsigned int clientID, unsigned long long nowMs, OcclusionInfo* out);

/* Mod parameters from the root channel, forwarded to the mod in every probe
   reply as "occcfg":"3,<p1>,...,<p14>" (072 section 2; 113 adds p13 OccWalls =
   walls measured per fan speaker, 0 = off, and p14 OccSplit = spread the traces
   over the two 20 Hz ticks). Old mods read only p1..p12. */
#define OCCLUSION_MOD_PARAM_COUNT 14
const char* occlusion_mod_param_name(int index);  /* root-channel key, NULL when out of range */
int occlusion_mod_param_default(int index);
int occlusion_mod_param_clamp(int index, double value); /* rounded + clamped to the key's range */
/* values: OCCLUSION_MOD_PARAM_COUNT entries (already clamped), NULL = defaults. */
void occlusion_set_mod_params(const int* values);
/* Insert ,"occcfg":"..." before the closing brace of a JSON object in out.
   Returns 1 when appended. HTTP listener thread. */
int occlusion_append_cfg_json(char* out, int outSize);

/* Plugin-side sound parameters from the root channel (072 section 4). */
#define OCCLUSION_ATTACK_MS_DEFAULT    500
#define OCCLUSION_RELEASE_MS_DEFAULT   250
#define OCCLUSION_SMOOTH_MS_MAX        5000
#define OCCLUSION_DIFFRACTION_DEFAULT  100
#define OCCLUSION_DIFFRACTION_MAX      300
/* Echo from the room factor the mod reports (natural caves without a zone; the mod sends
   0 for built rooms, doku 076). Needs EnableOcclusion=True. Default 100 again (096): caves
   must echo without a Reverb=True zone. 0 = off. Zones use CaveReverb instead. */
#define OCCLUSION_REVERB_DEFAULT       100
#define OCCLUSION_REVERB_MAX           200
/* Around-the-corner curve (kind D, B2): mild loss of highs, little volume loss.
   strength = OcclusionDiffraction / 100. At amount 1 / strength 1: -3 dB and
   a lowpass at 2.5 kHz (never below 1.2 kHz). Cutoff is only ever lowered. */
#define OCCLUSION_DIFFRACT_GAIN_LOSS  0.3f
#define OCCLUSION_DIFFRACT_CUTOFF     2500.0f
#define OCCLUSION_DIFFRACT_MIN_CUTOFF 1200.0f
void occlusion_apply_diffraction(float amount, float strength, float* gain, float* cutoffHz);

/* B1 smoothing per client: moves the gain factor, the cutoff (on a log scale)
   and the relay-direction weight towards their targets - attack time constant
   when getting more muffled, release when getting clearer. Keeps the last
   relay point so the direction can fade back after a D entry ended.
   First call for a client (or after 2 s without calls) jumps to the target. */
typedef struct OcclusionSmoothed {
    float gain;         /* factor 0..1 */
    float cutoffHz;
    float relayWeight;  /* 0 = speaker direction, 1 = relay point */
    float room;         /* smoothed room factor 0..1 (indoor reverb, B4) */
    int relayKnown;
    float relayX, relayY, relayZ; /* plugin coordinates */
} OcclusionSmoothed;
void occlusion_smooth(unsigned int clientID, unsigned long long nowMs, const OcclusionInfo* info,
    float targetGain, float targetCutoffHz, OcclusionSmoothed* out);

void occlusion_set_sound_params(float attackMs, float releaseMs, float diffractionPct, float reverbPct);
float occlusion_get_attack_ms(void);
float occlusion_get_release_ms(void);
float occlusion_get_diffraction(void); /* percent / 100 */
float occlusion_get_reverb(void);      /* percent / 100 */

/* Apply occlusion (0..1) to a computed gain and lowpass cutoff. Cutoff is
   only ever lowered. No-op for occ <= 0 or strength <= 0.
   strength = OcclusionIntensity / 100: 1 = the 8.0.8 curve (-12 dB, 900 Hz
   at full occlusion), 2 = twice the dB loss and the cutoff sweep continued
   (clamped at OCCLUSION_MIN_CUTOFF). */
void occlusion_apply(float occ, float strength, float* gain, float* cutoffHz);

/* Write the probe JSON response for a listener at plugin coordinates
   (meters, Y-up). Returns bytes written (0 on error / too small buffer).
   112: at most OCCLUSION_MAX_PROBES entries, chosen as described at
   OCCLUSION_HEAD_SLOTS; with up to 16 candidates every one of them is listed
   (nearest first), as before. nowMs = GetTickCount64(). HTTP listener thread. */
int occlusion_format_probes(char* out, int outSize,
    float localX, float localY, float localZ, unsigned long long nowMs);

/* 112: the listener's audio limits, published by the audio pass (callback
   thread) so the probe selection (HTTP thread) uses the same hear range as the
   audio: voiceCap = largest legal announced distance (0 = no cap), listenAdd =
   listener bonus in meters. Until the first call the old 60 m rule is used. */
void occlusion_set_hear_params(float voiceCap, float listenAdd);

/* 112: forget one client's values and smoothing (left the server / evicted),
   so a reused client ID does not inherit them. OCC entries for this ID that
   arrive within 500 ms afterwards (a reply the mod built before) are dropped.
   TS callback thread only (takes the writer lock; never the audio thread). */
void occlusion_forget_client(unsigned int clientID, unsigned long long nowMs);

/* Forget all stored values (unit tests, disconnect). */
void occlusion_clear(void);

/* Server switch from the root channel ([GLOBAL] EnableOcclusion=True, 064).
   Set by the server profile (callback thread) on apply/reset; read from any
   thread (single atomic). Off = the HTTP bridge neither stores OCC values nor
   answers with probes (the mod then traces nothing) and the audio path ignores
   occlusion. Switching off also forgets all stored values. Default: off. */
void occlusion_set_enabled(int enabled);
int occlusion_is_enabled(void);

/* Strength from the root channel ([GLOBAL] OcclusionIntensity=100, 069),
   percent, clamped to 0..OCCLUSION_INTENSITY_MAX. Same thread rules as the
   switch. occlusion_get_strength returns percent / 100 for occlusion_apply. */
void occlusion_set_intensity(float percent);
float occlusion_get_strength(void);

#endif /* CORE_PROXIMITY_OCCLUSION_H */
