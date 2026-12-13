#ifndef CORE_HUB_HUB_PARSER_H
#define CORE_HUB_HUB_PARSER_H

#include "core/proximity/occlusion.h" /* OCCLUSION_MOD_PARAM_COUNT (072) */

/*
 * Phase 9.2 — parse server settings from a channel description.
 *
 * Format (written by the server admin into the config channel description,
 * compatible with the old plugin's Root description):
 *
 *   [GLOBAL]
 *   AudioMaxVolume=1.0
 *   MinimumWisper=2 / MaximumWisper=10   (091: "MinimumWhisper" / "MaximumWhisper" too)
 *   MinimumNormal=5 / MaximumNormal=30
 *   MinimumShout=20 / MaximumShout=100
 *   ForceDistanceBasedMuting=True
 *   ForceAutomaticChanelSwitching=True
 *   ForceSpeakersOn=True        (speakers muted in TS -> out of the ingame channel, others
 *                                no longer hear that player; default off, doku 079)
 *   ForceRangesInFoundations=True (091, default off: every player sees the voice ranges in
 *                                Conan foundations (1 = 2.56 m) instead of meters AND ALL voice
 *                                ranges of this description are written in FOUNDATIONS:
 *                                MinimumWisper/Whisper .. MaximumShout, the same keys and
 *                                listenAddDistance in [RACE], Wisper/Normal/Shout in [ZONES],
 *                                DefaultDistance* in [DEFAULT_SETTINGS]. They are converted to
 *                                meters (x 2.56) when parsed. Not converted: zone corners,
 *                                GroundY/TopY, AudioMinDistance, AudioMaxVolume, FilterIntensity,
 *                                the Occ... / Occlusion... keys. The key may stand anywhere
 *                                in [GLOBAL].)
 *   RealisticAudio=True
 *   FilterIntensity=100
 *   EnableHrtf=True             (binaural HRTF for headphones, default off)
 *   EnableOcclusion=True        (mod-reported wall occlusion prototype, default off)
 *   OcclusionIntensity=100      (occlusion strength in percent, 0..300, default 100)
 *   OcclusionAttackMs=500 / OcclusionReleaseMs=250 / OcclusionDiffraction=100 / OcclusionReverb=100
 *                               (OcclusionReverb: echo outside Reverb=True zones from the mod's room
 *                                factor = natural caves without a zone, 0..200 %, default 100, needs
 *                                EnableOcclusion=True, 0 = no such echo; zones use CaveReverb)
 *   CaveReverb=70               (095: strength of the echo inside Reverb=True zones, 0..200 %,
 *                                default 70, 100 = the old fixed strength, 0 = no echo, only the
 *                                dull cave sound)
 *   OccFanEdge, OccNear, OccFar, OccDetourNear, OccDetourFar, OccDetourNearPct, OccDetourFarPct,
 *   OccSameBuilding, OccFloor, OccThin, OccBudget, OccFast   (mod parameters, doku 072)
 *   NicknameRandomizer=True
 *   IngameChannelPassword=secret
 *   [ZONES]
 *   [ZoneName=Cave1]            (also "Zone=" / "ZoneName=" without brackets)
 *   X1=.. Z1=.. .. X4=.. Z4=..  (quad corners, world meters)
 *   GroundY=.. TopY=..
 *   SoundProof=True / Reverb=True
 *   Wisper=.. Normal=.. Shout=..  (zone distance overrides; 091: "Whisper=" too)
 *
 * HTML line breaks (<br>, <br/>) are treated as newlines. Values are
 * validated (finite, clamped) before they land in the struct.  Single-number
 * values accept ONE decimal comma ("MaximumNormal=13,5" = 13.5, German
 * admins); the comma separated SteamID list is unaffected.
 *
 * Pure parse function — no state, no locks, no API. Any thread.
 */

#define HUB_CAVE_REVERB_DEFAULT 70
#define HUB_CAVE_REVERB_MAX     200
#define HUB_MAX_ZONES     16
#define HUB_ZONE_NAME_LEN 64
#define HUB_PASSWORD_LEN  128
#define HUB_MAX_RACES     16
#define HUB_RACE_NAME_LEN 64
#define HUB_MAX_STEAMIDS_PER_RACE 32

typedef struct HubZone {
    char name[HUB_ZONE_NAME_LEN];
    float x1, z1, x2, z2, x3, z3, x4, z4; /* quad corners, world meters */
    float groundY, topY;                  /* 0/0 = unbounded */
    float whisperDist, normalDist, shoutDist; /* 0 = no override */
    float audioMinDistance;               /* DRR reference, 0 = use global */
    float audioMaxVolume;                 /* gain override, 0 = use global */
    int soundproof;
    int reverb;
} HubZone;

/* [RACE] entry: per-race voice limits + listener bonus, members by SteamID64.
   Format: "Race=Name" starts an entry, "SteamID=(name)7656..,(name2)7656.."
   lists members, Minimum.../Maximum... keys override the global limits. */
typedef struct HubRace {
    char name[HUB_RACE_NAME_LEN];
    unsigned long long steamIDs[HUB_MAX_STEAMIDS_PER_RACE];
    int steamIDCount;
    float minWhisper, maxWhisper;
    float minNormal, maxNormal;
    float minShout, maxShout;
    float listenAddDistance; /* meters added when LISTENING to others */
} HubRace;

/* [DEFAULT_SETTINGS]: one-time defaults applied on the first connection to
   a server. 0 = key/distance absent (leave the user's value alone). */
typedef struct HubDefaults {
    int enabled;             /* EnableDefaultSettingsOnFirstConnection */
    int whisperKey, normalKey, shoutKey, voiceToggleKey;
    float distanceWhisper, distanceNormal, distanceShout;
} HubDefaults;

typedef struct HubSettings {
    int valid;              /* 1 when a [GLOBAL] section was found */

    float audioMaxVolume;    /* gain cap 0..2 (server "130" = 1.3); 1.0 when absent */
    float audioMinDistance;  /* DRR reference distance, meters; 1.0 default */
    float minWhisper, maxWhisper;
    float minNormal, maxNormal;
    float minShout, maxShout;

    int forceDistanceMuting;     /* server forces proximity muting on */
    int forceAutoChannelSwitch;  /* server forces hub<->ingame auto-move */
    int forceSpeakersOn;         /* 079: muted speakers -> hub, deaf speakers silenced */
    int forceRangesInFoundations; /* 091: show ranges in foundations; the voice ranges of this
                                     description are written in foundations (converted to
                                     meters by hub_parse_settings - every other field of this
                                     struct is in meters) */
    int nicknameRandomizer;      /* 1 = assign random digit nick ingame (default) */
    int realisticAudio;          /* 1 = Mumble-style spatial filter in open world */
    float filterIntensity;       /* 0..100 scales filter when realisticAudio=1 */
    int enableHrtf;              /* 1 = binaural HRTF in the post-process stage (default 0) */
    int enableOcclusion;         /* 1 = use mod-reported wall occlusion (prototype, default 0) */
    float occlusionIntensity;    /* 0..300 %, strength of the occlusion (069, default 100) */
    float occAttackMs, occReleaseMs;  /* 072: smoothing towards more / less occlusion (ms) */
    float occDiffraction;        /* 072: strength of the around-the-corner curve, 0..300 % */
    float occReverb;             /* 072: echo from the mod's room factor (no zone), 0..200 %, default 100 */
    float caveReverb;            /* 095: echo strength inside Reverb=True zones, 0..200 %, default 70 */
    float occDoorPct;            /* 113: a door counts as this much of a wall, 0..100 %, default 60 */
    float occWallMax;            /* 113: cap for several walls, 100..400 % of one wall, default 250 */
    int occModParams[OCCLUSION_MOD_PARAM_COUNT]; /* 072: forwarded to the mod (occcfg) */
    char ingameChannelPassword[HUB_PASSWORD_LEN];

    int zoneCount;
    HubZone zones[HUB_MAX_ZONES];

    int raceCount;
    HubRace races[HUB_MAX_RACES];

    HubDefaults defaults;
} HubSettings;

/* Fill out from description text. Returns 1 when a [GLOBAL] section was
   found (out->valid set), 0 otherwise (out reset to defaults). */
int hub_parse_settings(const char* description, HubSettings* out);

#endif /* CORE_HUB_HUB_PARSER_H */
