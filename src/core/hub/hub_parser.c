#include "core/hub/hub_parser.h"
#include "core/proximity/occlusion.h" /* OCCLUSION_INTENSITY_* (069) */

#include "core/config/range_units.h" /* 091: foundation edge for ForceRangesInFoundations */
#include "core/util/compat_crt.h"
#include "core/util/num_parse.h" /* num_strtod: "13,5" = 13.5 for single numbers */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define HUB_DESC_MAX 16384
#define HUB_DIST_MAX 1000.0f

/* ---- helpers ----------------------------------------------------------- */

/* Copy description into buf with <br>/<br/> converted to '\n'. */
static void hub_normalize_html(const char* description, char* buf, size_t bufLen) {
    size_t j = 0;
    for (const char* src = description; *src && j + 1 < bufLen;) {
        if (_strnicmp(src, "<br/>", 5) == 0) {
            buf[j++] = '\n';
            src += 5;
        }
        else if (_strnicmp(src, "<br>", 4) == 0) {
            buf[j++] = '\n';
            src += 4;
        }
        else {
            buf[j++] = *src++;
        }
    }
    buf[j] = '\0';
}

static char* hub_trim(char* line) {
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    char* end = line + strlen(line);
    while (end > line && (end[-1] == ' ' || end[-1] == '\t')) {
        *--end = '\0';
    }
    return line;
}

/* "Key=value" -> value pointer after '=', trimmed; NULL when key mismatch. */
static const char* hub_value_for(const char* line, const char* key) {
    const size_t keyLen = strlen(key);
    if (_strnicmp(line, key, keyLen) != 0) {
        return NULL;
    }
    const char* p = strchr(line + keyLen, '=');
    if (!p) {
        return NULL;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

/* Like hub_value_for, but the key must be followed by '=' (072: keys such as
   OccDetourNear / OccDetourNearPct share a prefix). */
static const char* hub_value_for_exact(const char* line, const char* key) {
    const size_t keyLen = strlen(key);
    if (_strnicmp(line, key, keyLen) != 0) {
        return NULL;
    }
    const char* p = line + keyLen;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p != '=') {
        return NULL;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

/* 072: mod-side occlusion parameters (forwarded to the mod as "occcfg"). */
static int hub_parse_occ_mod_param(const char* line, HubSettings* out) {
    for (int i = 0; i < OCCLUSION_MOD_PARAM_COUNT; i++) {
        const char* v = hub_value_for_exact(line, occlusion_mod_param_name(i));
        if (v) {
            out->occModParams[i] = occlusion_mod_param_clamp(i, num_strtod(v));
            return 1;
        }
    }
    return 0;
}

static int hub_parse_bool(const char* value) {
    return _strnicmp(value, "true", 4) == 0 || value[0] == '1';
}

/* Distance/volume value: finite and clamped to a sane range.  A single decimal
   comma ("13,5") counts as a decimal point; every key that goes through here
   holds ONE number (the only comma separated list, SteamID=, has its own
   parser). */
static float hub_parse_clamped(const char* value, float minV, float maxV) {
    float f = (float)num_strtod(value);
    if (!isfinite(f)) {
        return minV;
    }
    if (f < minV) f = minV;
    if (f > maxV) f = maxV;
    return f;
}

static void hub_defaults(HubSettings* out) {
    memset(out, 0, sizeof(*out));
    out->audioMaxVolume = 1.0f;
    out->audioMinDistance = 1.0f;
    out->filterIntensity = 100.0f;
    out->occlusionIntensity = (float)OCCLUSION_INTENSITY_DEFAULT;
    out->occAttackMs = (float)OCCLUSION_ATTACK_MS_DEFAULT;     /* 072 */
    out->occReleaseMs = (float)OCCLUSION_RELEASE_MS_DEFAULT;
    out->occDiffraction = (float)OCCLUSION_DIFFRACTION_DEFAULT;
    out->occReverb = (float)OCCLUSION_REVERB_DEFAULT;
    out->caveReverb = (float)HUB_CAVE_REVERB_DEFAULT; /* 095 */
    out->occDoorPct = (float)OCCLUSION_DOOR_PCT_DEFAULT; /* 113 */
    out->occWallMax = (float)OCCLUSION_WALL_MAX_DEFAULT;
    for (int i = 0; i < OCCLUSION_MOD_PARAM_COUNT; i++) {
        out->occModParams[i] = occlusion_mod_param_default(i);
    }
    out->nicknameRandomizer = 1; /* absent key = enabled (legacy servers) */
}

/* ---- [GLOBAL] section ---------------------------------------------------- */

/* AudioMaxVolume uses the OLD plugin's percent semantics: 130 means gain 1.3
   (the deployed Root descriptions are written that way). Values <= 3 are
   treated as a direct gain factor. Result clamped to 0..2. */
static float hub_parse_max_volume(const char* value) {
    float raw = hub_parse_clamped(value, 0.0f, 1000.0f);
    float gain = (raw > 3.0f) ? raw / 100.0f : raw;
    if (gain > 2.0f) {
        gain = 2.0f;
    }
    return gain;
}

static void hub_parse_global_line(const char* line, HubSettings* out) {
    const char* v;

    if ((v = hub_value_for(line, "AudioMaxVolume")) != NULL) {
        out->audioMaxVolume = hub_parse_max_volume(v);
    }
    else if ((v = hub_value_for(line, "AudioMinDistance")) != NULL) {
        out->audioMinDistance = hub_parse_clamped(v, 0.1f, HUB_DIST_MAX);
    }
    /* Both spellings, like [RACE]: the old plugin wrote "Wisper", admins
       naturally type "Whisper" — before 091 that was silently ignored here. */
    else if ((v = hub_value_for(line, "MinimumWhisper")) != NULL
        || (v = hub_value_for(line, "MinimumWisper")) != NULL) {
        out->minWhisper = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "MaximumWhisper")) != NULL
        || (v = hub_value_for(line, "MaximumWisper")) != NULL) {
        out->maxWhisper = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "MinimumNormal")) != NULL) {
        out->minNormal = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "MaximumNormal")) != NULL) {
        out->maxNormal = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "MinimumShout")) != NULL) {
        out->minShout = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "MaximumShout")) != NULL) {
        out->maxShout = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "ForceDistanceBasedMuting")) != NULL) {
        out->forceDistanceMuting = hub_parse_bool(v);
    }
    else if ((v = hub_value_for(line, "ForceAutomaticChanelSwitching")) != NULL) {
        out->forceAutoChannelSwitch = hub_parse_bool(v);
    }
    else if ((v = hub_value_for(line, "ForceSpeakersOn")) != NULL) {
        out->forceSpeakersOn = hub_parse_bool(v);
    }
    else if ((v = hub_value_for(line, "ForceRangesInFoundations")) != NULL) {
        out->forceRangesInFoundations = hub_parse_bool(v);
    }
    else if ((v = hub_value_for(line, "NicknameRandomizer")) != NULL) {
        out->nicknameRandomizer = hub_parse_bool(v);
    }
    else if ((v = hub_value_for(line, "RealisticAudio")) != NULL) {
        out->realisticAudio = hub_parse_bool(v);
    }
    else if ((v = hub_value_for(line, "EnableHrtf")) != NULL) {
        out->enableHrtf = hub_parse_bool(v);
    }
    else if ((v = hub_value_for(line, "EnableOcclusion")) != NULL) {
        out->enableOcclusion = hub_parse_bool(v);
    }
    else if ((v = hub_value_for(line, "OcclusionIntensity")) != NULL) {
        out->occlusionIntensity = hub_parse_clamped(v, 0.0f, (float)OCCLUSION_INTENSITY_MAX);
    }
    else if ((v = hub_value_for(line, "FilterIntensity")) != NULL
        || (v = hub_value_for(line, "hubAudioFilterIntensity")) != NULL) {
        out->filterIntensity = hub_parse_clamped(v, 0.0f, 100.0f);
    }
    else if ((v = hub_value_for(line, "IngameChannelPassword")) != NULL) {
        strncpy_s(out->ingameChannelPassword, sizeof(out->ingameChannelPassword), v, _TRUNCATE);
    }
    /* 072: occlusion sound parameters + mod parameters */
    else if ((v = hub_value_for_exact(line, "OcclusionAttackMs")) != NULL) {
        out->occAttackMs = hub_parse_clamped(v, 0.0f, (float)OCCLUSION_SMOOTH_MS_MAX);
    }
    else if ((v = hub_value_for_exact(line, "OcclusionReleaseMs")) != NULL) {
        out->occReleaseMs = hub_parse_clamped(v, 0.0f, (float)OCCLUSION_SMOOTH_MS_MAX);
    }
    else if ((v = hub_value_for_exact(line, "OcclusionDiffraction")) != NULL) {
        out->occDiffraction = hub_parse_clamped(v, 0.0f, (float)OCCLUSION_DIFFRACTION_MAX);
    }
    else if ((v = hub_value_for_exact(line, "OcclusionReverb")) != NULL) {
        out->occReverb = hub_parse_clamped(v, 0.0f, (float)OCCLUSION_REVERB_MAX);
    }
    else if ((v = hub_value_for_exact(line, "CaveReverb")) != NULL) {
        out->caveReverb = hub_parse_clamped(v, 0.0f, (float)HUB_CAVE_REVERB_MAX);
    }
    else if ((v = hub_value_for_exact(line, "OcclusionDoorPct")) != NULL) { /* 113 */
        out->occDoorPct = hub_parse_clamped(v, 0.0f, (float)OCCLUSION_DOOR_PCT_MAX);
    }
    else if ((v = hub_value_for_exact(line, "OcclusionWallMax")) != NULL) {
        out->occWallMax = hub_parse_clamped(v, (float)OCCLUSION_WALL_MAX_MIN, (float)OCCLUSION_WALL_MAX_MAX);
    }
    else {
        hub_parse_occ_mod_param(line, out);
    }
}

/* ---- [RACE] section -------------------------------------------------------- */

/* "SteamID=(name)7656..., (name2)7656..." — the "(name)" prefix is optional
   and ignored; IDs are comma-separated SteamID64 values. */
static void hub_parse_race_steamids(const char* list, HubRace* race) {
    const char* p = list;
    while (*p && race->steamIDCount < HUB_MAX_STEAMIDS_PER_RACE) {
        while (*p == ' ' || *p == '\t' || *p == ',') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        if (*p == '(') {
            const char* close = strchr(p, ')');
            if (!close) {
                break; /* malformed "(name" without ')' — stop safely */
            }
            p = close + 1;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
        }
        char* end = NULL;
        const unsigned long long id = strtoull(p, &end, 10);
        if (end == p) {
            p++; /* no digits here — skip one char, never loop forever */
            continue;
        }
        if (id > 0ULL) {
            race->steamIDs[race->steamIDCount++] = id;
        }
        p = end;
    }
}

static void hub_parse_race_line(const char* line, HubRace* race) {
    const char* v;

    if ((v = hub_value_for(line, "SteamID")) != NULL) {
        hub_parse_race_steamids(v, race);
    }
    else if ((v = hub_value_for(line, "MinimumWhisper")) != NULL
        || (v = hub_value_for(line, "MinimumWisper")) != NULL) {
        race->minWhisper = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "MaximumWhisper")) != NULL
        || (v = hub_value_for(line, "MaximumWisper")) != NULL) {
        race->maxWhisper = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "MinimumNormal")) != NULL) {
        race->minNormal = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "MaximumNormal")) != NULL) {
        race->maxNormal = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "MinimumShout")) != NULL) {
        race->minShout = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "MaximumShout")) != NULL) {
        race->maxShout = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "listenAddDistance")) != NULL) {
        race->listenAddDistance = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
}

/* ---- [DEFAULT_SETTINGS] section --------------------------------------------- */

static int hub_parse_key(const char* value) {
    const int key = atoi(value);
    return (key > 0 && key < 256) ? key : 0;
}

static void hub_parse_defaults_line(const char* line, HubDefaults* def) {
    const char* v;

    if ((v = hub_value_for(line, "EnableDefaultSettingsOnFirstConnection")) != NULL) {
        def->enabled = hub_parse_bool(v);
    }
    /* 091: both spellings, like [GLOBAL] / [RACE] / [ZONES]. */
    else if ((v = hub_value_for(line, "DefaultWhisperKey")) != NULL
        || (v = hub_value_for(line, "DefaultWisperKey")) != NULL) {
        def->whisperKey = hub_parse_key(v);
    }
    else if ((v = hub_value_for(line, "DefaultNormalKey")) != NULL) {
        def->normalKey = hub_parse_key(v);
    }
    else if ((v = hub_value_for(line, "DefaultShoutKey")) != NULL) {
        def->shoutKey = hub_parse_key(v);
    }
    else if ((v = hub_value_for(line, "DefaultVoiceToggleKey")) != NULL) {
        def->voiceToggleKey = hub_parse_key(v);
    }
    else if ((v = hub_value_for(line, "DefaultDistanceWhisper")) != NULL
        || (v = hub_value_for(line, "DefaultDistanceWisper")) != NULL) {
        def->distanceWhisper = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "DefaultDistanceNormal")) != NULL) {
        def->distanceNormal = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
    else if ((v = hub_value_for(line, "DefaultDistanceShout")) != NULL) {
        def->distanceShout = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    }
}

/* ---- [ZONES] section ------------------------------------------------------ */

/* Zone header: "[ZoneName=X]", "[Zone=X]", "ZoneName=X" or "Zone=X".
   Returns name start + length, or NULL. */
static const char* hub_zone_header_name(const char* line, size_t* outLen) {
    const char* nameStart = NULL;
    if (line[0] == '[') {
        if (_strnicmp(line, "[ZoneName=", 10) == 0) {
            nameStart = line + 10;
        }
        else if (_strnicmp(line, "[Zone=", 6) == 0) {
            nameStart = line + 6;
        }
        if (nameStart) {
            const char* end = strchr(nameStart, ']');
            *outLen = end ? (size_t)(end - nameStart) : strlen(nameStart);
        }
    }
    else if (_strnicmp(line, "ZoneName=", 9) == 0) {
        nameStart = line + 9;
        *outLen = strlen(nameStart);
    }
    else if (_strnicmp(line, "Zone=", 5) == 0) {
        nameStart = line + 5;
        *outLen = strlen(nameStart);
    }
    return (nameStart && *outLen > 0) ? nameStart : NULL;
}

static void hub_parse_zone_line(const char* line, HubZone* zone) {
    const char* v;

    if ((v = hub_value_for(line, "X1")) != NULL) zone->x1 = hub_parse_clamped(v, -1e7f, 1e7f);
    else if ((v = hub_value_for(line, "Z1")) != NULL) zone->z1 = hub_parse_clamped(v, -1e7f, 1e7f);
    else if ((v = hub_value_for(line, "X2")) != NULL) zone->x2 = hub_parse_clamped(v, -1e7f, 1e7f);
    else if ((v = hub_value_for(line, "Z2")) != NULL) zone->z2 = hub_parse_clamped(v, -1e7f, 1e7f);
    else if ((v = hub_value_for(line, "X3")) != NULL) zone->x3 = hub_parse_clamped(v, -1e7f, 1e7f);
    else if ((v = hub_value_for(line, "Z3")) != NULL) zone->z3 = hub_parse_clamped(v, -1e7f, 1e7f);
    else if ((v = hub_value_for(line, "X4")) != NULL) zone->x4 = hub_parse_clamped(v, -1e7f, 1e7f);
    else if ((v = hub_value_for(line, "Z4")) != NULL) zone->z4 = hub_parse_clamped(v, -1e7f, 1e7f);
    else if ((v = hub_value_for(line, "AudioMinDistance")) != NULL) zone->audioMinDistance = hub_parse_clamped(v, 0.1f, HUB_DIST_MAX);
    else if ((v = hub_value_for(line, "AudioMaxVolume")) != NULL) zone->audioMaxVolume = hub_parse_max_volume(v);
    else if ((v = hub_value_for(line, "GroundY")) != NULL) zone->groundY = hub_parse_clamped(v, -1e7f, 1e7f);
    else if ((v = hub_value_for(line, "TopY")) != NULL) zone->topY = hub_parse_clamped(v, -1e7f, 1e7f);
    else if ((v = hub_value_for(line, "Whisper")) != NULL
        || (v = hub_value_for(line, "Wisper")) != NULL) zone->whisperDist = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    else if ((v = hub_value_for(line, "Normal")) != NULL) zone->normalDist = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    else if ((v = hub_value_for(line, "Shout")) != NULL) zone->shoutDist = hub_parse_clamped(v, 0.0f, HUB_DIST_MAX);
    else if ((v = hub_value_for(line, "SoundProof")) != NULL) zone->soundproof = hub_parse_bool(v);
    else if ((v = hub_value_for(line, "Reverb")) != NULL) zone->reverb = hub_parse_bool(v);
}

/* ---- 091 ForceRangesInFoundations: admin values in foundations -> meters ----- */

/* One voice range written in foundations -> meters, kept inside the same
   ceiling the parser applies to every distance (1000 F would be 2560 m).
   0 ("not set" / "no override") stays 0. */
static float hub_foundations_to_meters(float foundations) {
    const float meters = range_to_meters(foundations, 1);
    return (meters > HUB_DIST_MAX) ? HUB_DIST_MAX : meters;
}

/* Runs once at the END of hub_parse_settings, because the key may stand
   anywhere in [GLOBAL] - also after the values it changes.  Converts exactly
   the voice ranges (the six global limits, the same six + the listen bonus of
   every race, the zone voice overrides, the [DEFAULT_SETTINGS] distances).
   Everything that is not a voice range keeps its value: zone corners, GroundY /
   TopY, AudioMinDistance, AudioMaxVolume, FilterIntensity, the Occ... / Occlusion... keys,
   SteamIDs, passwords.  Each value was parsed once and is converted once, so a
   race that inherited the global limits is converted like everything else. */
static void hub_convert_ranges_to_meters(HubSettings* out) {
    out->minWhisper = hub_foundations_to_meters(out->minWhisper);
    out->maxWhisper = hub_foundations_to_meters(out->maxWhisper);
    out->minNormal = hub_foundations_to_meters(out->minNormal);
    out->maxNormal = hub_foundations_to_meters(out->maxNormal);
    out->minShout = hub_foundations_to_meters(out->minShout);
    out->maxShout = hub_foundations_to_meters(out->maxShout);

    for (int i = 0; i < out->raceCount && i < HUB_MAX_RACES; i++) {
        HubRace* race = &out->races[i];
        race->minWhisper = hub_foundations_to_meters(race->minWhisper);
        race->maxWhisper = hub_foundations_to_meters(race->maxWhisper);
        race->minNormal = hub_foundations_to_meters(race->minNormal);
        race->maxNormal = hub_foundations_to_meters(race->maxNormal);
        race->minShout = hub_foundations_to_meters(race->minShout);
        race->maxShout = hub_foundations_to_meters(race->maxShout);
        race->listenAddDistance = hub_foundations_to_meters(race->listenAddDistance);
    }

    for (int i = 0; i < out->zoneCount && i < HUB_MAX_ZONES; i++) {
        HubZone* zone = &out->zones[i];
        zone->whisperDist = hub_foundations_to_meters(zone->whisperDist);
        zone->normalDist = hub_foundations_to_meters(zone->normalDist);
        zone->shoutDist = hub_foundations_to_meters(zone->shoutDist);
    }

    out->defaults.distanceWhisper = hub_foundations_to_meters(out->defaults.distanceWhisper);
    out->defaults.distanceNormal = hub_foundations_to_meters(out->defaults.distanceNormal);
    out->defaults.distanceShout = hub_foundations_to_meters(out->defaults.distanceShout);
}

/* ---- main entry -------------------------------------------------------------- */

int hub_parse_settings(const char* description, HubSettings* out) {
    if (!out) {
        return 0;
    }
    hub_defaults(out);
    if (!description || description[0] == '\0') {
        return 0;
    }

    static const char delims[] = "\n\r";
    char buf[HUB_DESC_MAX];
    hub_normalize_html(description, buf, sizeof(buf));

    enum { SEC_NONE, SEC_GLOBAL, SEC_ZONES, SEC_RACE, SEC_DEFAULTS, SEC_OTHER } section = SEC_NONE;
    HubZone* zone = NULL;
    HubRace* race = NULL;

    char* context = NULL;
    for (char* raw = strtok_s(buf, delims, &context); raw != NULL;
        raw = strtok_s(NULL, delims, &context)) {
        char* line = hub_trim(raw);
        if (line[0] == '\0') {
            continue;
        }

        /* Section switches. Zone headers ([Zone=..]) also start with '[' and
           must not be mistaken for a new section. */
        size_t zoneNameLen = 0;
        const char* zoneName = (section == SEC_ZONES)
            ? hub_zone_header_name(line, &zoneNameLen) : NULL;

        if (line[0] == '[' && !zoneName) {
            if (_strnicmp(line, "[GLOBAL]", 8) == 0) {
                section = SEC_GLOBAL;
                out->valid = 1;
            }
            else if (_strnicmp(line, "[ZONES]", 7) == 0) {
                section = SEC_ZONES;
                zone = NULL;
            }
            else if (_strnicmp(line, "[RACE]", 6) == 0) {
                section = SEC_RACE;
                race = NULL;
            }
            else if (_strnicmp(line, "[DEFAULT_SETTINGS]", 18) == 0) {
                section = SEC_DEFAULTS;
            }
            else {
                section = SEC_OTHER;
                zone = NULL;
                race = NULL;
            }
            continue;
        }

        if (section == SEC_GLOBAL) {
            hub_parse_global_line(line, out);
        }
        else if (section == SEC_ZONES) {
            if (!zoneName) {
                zoneName = hub_zone_header_name(line, &zoneNameLen);
            }
            if (zoneName) {
                if (out->zoneCount >= HUB_MAX_ZONES) {
                    zone = NULL;
                    continue;
                }
                zone = &out->zones[out->zoneCount++];
                memset(zone, 0, sizeof(*zone));
                if (zoneNameLen >= sizeof(zone->name)) {
                    zoneNameLen = sizeof(zone->name) - 1;
                }
                memcpy(zone->name, zoneName, zoneNameLen);
                zone->name[zoneNameLen] = '\0';
            }
            else if (zone) {
                hub_parse_zone_line(line, zone);
            }
        }
        else if (section == SEC_RACE) {
            const char* raceName = hub_value_for(line, "Race");
            /* "Race=Name" starts a new race entry; every other line belongs
               to the current one. */
            if (raceName && _strnicmp(line, "Race", 4) == 0 && line[4] == '=') {
                if (out->raceCount >= HUB_MAX_RACES) {
                    race = NULL;
                    continue;
                }
                race = &out->races[out->raceCount++];
                memset(race, 0, sizeof(*race));
                strncpy_s(race->name, sizeof(race->name), raceName, _TRUNCATE);
                /* Race limits default to the global hub limits. */
                race->minWhisper = out->minWhisper;
                race->maxWhisper = out->maxWhisper;
                race->minNormal = out->minNormal;
                race->maxNormal = out->maxNormal;
                race->minShout = out->minShout;
                race->maxShout = out->maxShout;
            }
            else if (race) {
                hub_parse_race_line(line, race);
            }
        }
        else if (section == SEC_DEFAULTS) {
            hub_parse_defaults_line(line, &out->defaults);
        }
    }

    if (out->forceRangesInFoundations) {
        hub_convert_ranges_to_meters(out);
    }

    return out->valid;
}
