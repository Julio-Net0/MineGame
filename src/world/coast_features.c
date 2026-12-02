#include "world/coast_features.h"
#include "core/fileio.h"
#include "core/hash.h"
#include "core/log.h"
#include "core/noise.h"
#include "third_party/cJSON.h"
#include "world/terrain_shape.h"
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>

typedef enum {
  COAST_FIELD_DETAIL = 0,
  COAST_FIELD_FJORD,
  COAST_FIELD_FJORD_MASK,
  COAST_FIELD_DEEP_ISLANDS,
  COAST_FIELD_ARCHIPELAGO,
  COAST_FIELD_COUNT
} CoastField;

typedef struct {
  // Largest shift of S in blocks, and the half-width of the band around S = 0
  // where it applies.
  float Amplitude;
  float Band;
} CoastDetailParams;

typedef struct {
  // How far inland an inlet cuts, the band it applies in on land and the
  // much narrower one at sea (so inlets do not groove the shelf), the
  // exponent that thins the ridged lines, and the mask value above which
  // fjords appear (fully MaskFade above it).
  float Depth;
  float Band;
  float SeaBand;
  int Sharpness;
  float MaskThreshold;
  float MaskFade;
} FjordParams;

// Islands from a noise field: S = (n - Threshold) / |grad n| inside, times
// Flank outside the shore, so the underwater flanks fall off steeply. They
// appear where the continent's S lies below GateNone (full strength below
// GateFull) and, with an outer gate, above OuterNone (full above OuterFull).
typedef struct {
  bool Enabled;
  bool HasOuter;
  float Threshold;
  float GateNone;
  float GateFull;
  float OuterFull;
  float OuterNone;
  float Flank;
} NoiseIslandParams;

// Hotspot chains: one chance per Cell x Cell grid cell of a chain of
// MinCount..MaxCount islands Spacing apart, shrinking from MaxRadius to
// MinRadius along it. Each island has a shore radius r and peaks at
// PeakFraction * r of S with the (1 - d)^2 profile, d = distance / (2r).
typedef struct {
  bool Enabled;
  int Cell;
  float Chance;
  int MinCount;
  int MaxCount;
  float Spacing;
  float MinRadius;
  float MaxRadius;
  float PeakFraction;
  float GateNone;
  float GateFull;
  float Flank;
  // Shore wobble: the coast detail field, read at WOBBLE_SCALE times the
  // coordinates so its features match an island's size, moves each shore by
  // up to this fraction of its radius, so islands are not perfect circles.
  float Wobble;
} HotspotParams;

typedef struct {
  bool Loaded;
  CoastDetailParams Detail;
  FjordParams Fjords;
  NoiseIslandParams DeepIslands;
  HotspotParams Hotspots;
  NoiseIslandParams Archipelago;
  NoiseFieldDesc Descs[COAST_FIELD_COUNT];
  NoiseField Fields[COAST_FIELD_COUNT];
} CoastState;

static const char *const FIELD_KEYS[COAST_FIELD_COUNT] = {
    "coastDetail", "coastFjord", "coastFjordMask", "islandDeep",
    "islandArchipelago"};

static const uint64_t FIELD_SALTS[COAST_FIELD_COUNT] = {
    0xC0A5700000000001ULL, 0xC0A5700000000002ULL, 0xC0A5700000000003ULL,
    0xC0A5700000000004ULL, 0xC0A5700000000005ULL};

static const uint64_t HOTSPOT_SALT = 0xC0A57000B07590ULL;

enum { WOBBLE_SCALE = 8 };

// Spacing of chain islands varies within [SPACING_LOW, SPACING_LOW +
// SPACING_SPAN] of the configured spacing.
static const float SPACING_LOW = 0.8F;
static const float SPACING_SPAN = 0.4F;

// S below every feature: what an inactive island evaluates to.
static const float COAST_FLOOR = -1.0e9F;

static CoastState *GetCoastState(void) {
  static CoastState SState;
  return &SState;
}

static void DefineFields(CoastState *State) {
  for (int Field = 0; Field < COAST_FIELD_COUNT; Field++) {
    if (!NoiseFieldDefine(&State->Fields[Field], &State->Descs[Field],
                          FIELD_SALTS[Field])) {
      LogError("COAST: noise field table is full; field '%s' samples as 0",
               FIELD_KEYS[Field]);
    }
  }
}

void InitCoastFeatures(void) {
  const struct {
    NoiseFractal Fractal;
    int Octaves;
    float Wavelength;
  } DEFAULTS[COAST_FIELD_COUNT] = {{NOISE_FRACTAL_FBM, 4, 2048.0F},
                                   {NOISE_FRACTAL_RIDGED, 2, 1600.0F},
                                   {NOISE_FRACTAL_FBM, 1, 12000.0F},
                                   {NOISE_FRACTAL_FBM, 3, 1800.0F},
                                   {NOISE_FRACTAL_FBM, 3, 900.0F}};
  CoastState *State = GetCoastState();
  State->Loaded = false;
  for (int Field = 0; Field < COAST_FIELD_COUNT; Field++) {
    NoiseFieldDesc Desc = NoiseDefaultDesc();
    Desc.Kind = NOISE_KIND_GRADIENT;
    Desc.Fractal = DEFAULTS[Field].Fractal;
    Desc.Octaves = DEFAULTS[Field].Octaves;
    Desc.Frequency = 1.0F / DEFAULTS[Field].Wavelength;
    State->Descs[Field] = Desc;
    State->Fields[Field] = NOISE_FIELD_INVALID;
  }
  DefineFields(State);
}

void LoadCoastNoise(const char *FilePath) {
  CoastState *State = GetCoastState();
  char *Content = ReadTextFile(FilePath);
  cJSON *Json = (Content != NULL) ? cJSON_Parse(Content) : NULL;
  free(Content);
  if (Json == NULL) {
    LogWarn("COAST: could not read %s, keeping default coast fields", FilePath);
    return;
  }
  for (int Field = 0; Field < COAST_FIELD_COUNT; Field++) {
    const cJSON *Item = cJSON_GetObjectItemCaseSensitive(Json, FIELD_KEYS[Field]);
    if (cJSON_IsObject(Item) != 0) {
      ReadNoiseFieldDesc(Item, &State->Descs[Field], FilePath);
    }
  }
  cJSON_Delete(Json);
  DefineFields(State);
}

static float ReadNumber(const cJSON *Object, const char *Key, float Fallback) {
  const cJSON *Item = cJSON_GetObjectItemCaseSensitive(Object, Key);
  return (cJSON_IsNumber(Item) != 0) ? (float)Item->valuedouble : Fallback;
}

static bool ParseNoiseIslands(const cJSON *Json, const char *Key,
                              NoiseIslandParams *Out) {
  const cJSON *Node = cJSON_GetObjectItemCaseSensitive(Json, Key);
  Out->Enabled = cJSON_IsObject(Node) != 0;
  if (!Out->Enabled) {
    return true;
  }
  const float DEFAULT_FLANK = 6.0F;
  Out->Threshold = ReadNumber(Node, "threshold", 1.0F);
  Out->GateNone = ReadNumber(Node, "gateNone", 0.0F);
  Out->GateFull = ReadNumber(Node, "gateFull", 0.0F);
  Out->HasOuter = cJSON_GetObjectItemCaseSensitive(Node, "outerNone") != NULL;
  Out->OuterFull = ReadNumber(Node, "outerFull", 0.0F);
  Out->OuterNone = ReadNumber(Node, "outerNone", 0.0F);
  Out->Flank = ReadNumber(Node, "flank", DEFAULT_FLANK);
  return Out->Flank >= 1.0F && Out->GateFull != Out->GateNone &&
         (!Out->HasOuter || Out->OuterFull != Out->OuterNone);
}

static bool ParseHotspots(const cJSON *Json, HotspotParams *Out) {
  const cJSON *Node = cJSON_GetObjectItemCaseSensitive(Json, "hotspots");
  Out->Enabled = cJSON_IsObject(Node) != 0;
  if (!Out->Enabled) {
    return true;
  }
  const float DEFAULT_FLANK = 6.0F;
  const float DEFAULT_PEAK = 0.75F;
  Out->Cell = (int)ReadNumber(Node, "cell", 0.0F);
  Out->Chance = ReadNumber(Node, "chance", 0.0F);
  Out->MinCount = (int)ReadNumber(Node, "minCount", 1.0F);
  Out->MaxCount = (int)ReadNumber(Node, "maxCount", 1.0F);
  Out->Spacing = ReadNumber(Node, "spacing", 0.0F);
  Out->MinRadius = ReadNumber(Node, "minRadius", 0.0F);
  Out->MaxRadius = ReadNumber(Node, "maxRadius", 0.0F);
  Out->PeakFraction = ReadNumber(Node, "peakFraction", DEFAULT_PEAK);
  Out->GateNone = ReadNumber(Node, "gateNone", 0.0F);
  Out->GateFull = ReadNumber(Node, "gateFull", 0.0F);
  Out->Flank = ReadNumber(Node, "flank", DEFAULT_FLANK);
  Out->Wobble = ReadNumber(Node, "wobble", 0.0F);
  // A chain must fit its own cell and its neighbours, the only cells a column
  // looks at: its length plus the widest island at both ends.
  const float ENDS = 2.0F;
  float Reach = ((float)(Out->MaxCount - 1) * Out->Spacing *
                 (SPACING_LOW + SPACING_SPAN)) +
                (ENDS * Out->MaxRadius * (1.0F + Out->Wobble));
  return Out->Cell > 0 && Out->MinCount >= 1 && Out->MaxCount >= Out->MinCount &&
         Out->MinRadius > 0.0F && Out->MaxRadius >= Out->MinRadius &&
         Out->Flank >= 1.0F && Out->GateFull != Out->GateNone &&
         Reach <= (float)Out->Cell;
}

void LoadCoastFeatures(const char *FilePath) {
  CoastState *State = GetCoastState();
  State->Loaded = false;
  char *Content = ReadTextFile(FilePath);
  cJSON *Json = (Content != NULL) ? cJSON_Parse(Content) : NULL;
  free(Content);
  if (Json == NULL) {
    LogError("COAST: could not read %s; coasts stay plain and there are no "
             "islands",
             FilePath);
    return;
  }
  const cJSON *Detail = cJSON_GetObjectItemCaseSensitive(Json, "detail");
  State->Detail = (CoastDetailParams){.Amplitude = ReadNumber(Detail, "amplitude", 0.0F),
                                      .Band = ReadNumber(Detail, "band", 1.0F)};
  const cJSON *Fjords = cJSON_GetObjectItemCaseSensitive(Json, "fjords");
  State->Fjords = (FjordParams){.Depth = ReadNumber(Fjords, "depth", 0.0F),
                                .Band = ReadNumber(Fjords, "band", 1.0F),
                                .SeaBand = ReadNumber(Fjords, "seaBand", 1.0F),
                                .Sharpness = (int)ReadNumber(Fjords, "sharpness", 1.0F),
                                .MaskThreshold = ReadNumber(Fjords, "maskThreshold", 0.0F),
                                .MaskFade = ReadNumber(Fjords, "maskFade", 1.0F)};
  bool Ok = State->Detail.Band > 0.0F && State->Fjords.Band > 0.0F &&
            State->Fjords.SeaBand > 0.0F &&
            State->Fjords.Sharpness >= 1 && State->Fjords.MaskFade > 0.0F &&
            ParseNoiseIslands(Json, "deepIslands", &State->DeepIslands) &&
            ParseNoiseIslands(Json, "archipelago", &State->Archipelago) &&
            ParseHotspots(Json, &State->Hotspots);
  cJSON_Delete(Json);
  if (!Ok) {
    LogError("COAST: %s rejected (bands, sharpness and flanks must be "
             "positive, gates distinct, chains within one cell); coasts stay "
             "plain and there are no islands",
             FilePath);
    return;
  }
  State->Loaded = true;
  LogInfo("COAST: coast features loaded from %s", FilePath);
}

// (1 - x^2)^2 for |x| < 1, else 0.
static float BandWeight(float Value, float HalfWidth) {
  float Unit = Value / HalfWidth;
  if (Unit <= -1.0F || Unit >= 1.0F) {
    return 0.0F;
  }
  float Rest = 1.0F - (Unit * Unit);
  return Rest * Rest;
}

// 0 where the continent's S is at or above GateNone, 1 at or below GateFull,
// a smooth ramp between.
static float GateWeight(float Continent, float GateNone, float GateFull) {
  const float SMOOTH_A = 3.0F;
  const float SMOOTH_B = 2.0F;
  float Unit = (Continent - GateNone) / (GateFull - GateNone);
  Unit = fminf(fmaxf(Unit, 0.0F), 1.0F);
  return Unit * Unit * (SMOOTH_A - (SMOOTH_B * Unit));
}

// An island S under a gate: full value inside the gate, sinking out of reach
// of the continent's S as the gate closes, so an island never ends in a cut.
static float GateIsland(float IslandCoast, float Gate) {
  const float SINK = 4000.0F;
  return IslandCoast - ((1.0F - Gate) * SINK);
}

// A coast field's value at a block column, exact at any distance.
static float FieldValue(const CoastState *State, CoastField Field, int X, int Z,
                        uint64_t Seed) {
  return (float)NoiseSampleGrad2D(State->Fields[Field], Seed, X, Z, 0.0, 0.0)
      .Value;
}

static float IntegerPower(float Base, int Exponent) {
  float Result = 1.0F;
  for (int Idx = 0; Idx < Exponent; Idx++) {
    Result *= Base;
  }
  return Result;
}

static float CoastDetail(const CoastState *State, int X, int Z, uint64_t Seed,
                         float Coast, float DetailNoise) {
  float Shift = 0.0F;
  float DetailWeight = BandWeight(Coast, State->Detail.Band);
  if (DetailWeight > 0.0F && State->Detail.Amplitude > 0.0F) {
    Shift += State->Detail.Amplitude * DetailWeight * DetailNoise;
  }
  float FjordWeight = BandWeight(
      Coast, (Coast >= 0.0F) ? State->Fjords.Band : State->Fjords.SeaBand);
  if (FjordWeight > 0.0F && State->Fjords.Depth > 0.0F) {
    float Mask = FieldValue(State, COAST_FIELD_FJORD_MASK, X, Z, Seed);
    float MaskWeight = fminf(
        fmaxf((Mask - State->Fjords.MaskThreshold) / State->Fjords.MaskFade, 0.0F),
        1.0F);
    if (MaskWeight > 0.0F) {
      float Ridge = fmaxf(FieldValue(State, COAST_FIELD_FJORD, X, Z, Seed), 0.0F);
      Shift -= State->Fjords.Depth * FjordWeight * MaskWeight *
               IntegerPower(Ridge, State->Fjords.Sharpness);
    }
  }
  return Coast + Shift;
}

static float NoiseIsland(const CoastState *State, CoastField Field,
                         const NoiseIslandParams *Params, int X, int Z,
                         uint64_t Seed, float Continent) {
  const double MIN_GRADIENT = 2.0e-4;
  if (!Params->Enabled) {
    return COAST_FLOOR;
  }
  float Gate = GateWeight(Continent, Params->GateNone, Params->GateFull);
  if (Params->HasOuter) {
    Gate *= GateWeight(Continent, Params->OuterNone, Params->OuterFull);
  }
  if (Gate <= 0.0F) {
    return COAST_FLOOR;
  }
  NoiseGrad Sample = NoiseSampleGrad2D(State->Fields[Field], Seed, X, Z, 0.0, 0.0);
  double Gradient = sqrt((Sample.Dx * Sample.Dx) + (Sample.Dz * Sample.Dz));
  double Coast =
      (Sample.Value - (double)Params->Threshold) / fmax(Gradient, MIN_GRADIENT);
  if (Coast < 0.0) {
    Coast *= (double)Params->Flank;
  }
  return GateIsland((float)Coast, Gate);
}

// Uniform in [0, 1) from 24 bits of Bits starting at Shift.
static float HashUnit(uint64_t Bits, unsigned int Shift) {
  const uint64_t MASK = 0xFFFFFFU;
  const float SCALE = 1.0F / 16777216.0F;
  return (float)((Bits >> Shift) & MASK) * SCALE;
}

// The highest island S of the chain seeded in grid cell (CellX, CellZ) at
// block column (X, Z); COAST_FLOOR when the cell has no chain.
static float HotspotChain(const HotspotParams *Params, int CellX, int CellZ,
                          int X, int Z, uint64_t Seed, float WobbleNoise) {
  const unsigned int HALF_BITS = 32U;
  const unsigned int SHIFT_B = 24U;
  const unsigned int SHIFT_C = 40U;
  const float JITTER_LOW = 0.2F;
  const float JITTER_SPAN = 0.6F;
  const float MIN_DIRECTION = 0.1F;
  const float UNIT_TO_SIGNED = 2.0F;
  const float BASE_DIAMETERS = 2.0F; // d = distance / (2 * shore radius)
  const float SHORE_LEVEL = 0.25F; // (1 - d)^2 at the shore, d = 0.5

  uint64_t Key = ((uint64_t)(uint32_t)CellX << HALF_BITS) | (uint64_t)(uint32_t)CellZ;
  uint64_t Bits = SplitMix64(Key ^ Seed ^ HOTSPOT_SALT);
  if (HashUnit(Bits, 0U) >= Params->Chance) {
    return COAST_FLOOR;
  }
  uint64_t More = SplitMix64(Bits);
  float Cell = (float)Params->Cell;
  float OriginX = ((float)CellX + JITTER_LOW + (JITTER_SPAN * HashUnit(Bits, SHIFT_B))) * Cell;
  float OriginZ = ((float)CellZ + JITTER_LOW + (JITTER_SPAN * HashUnit(Bits, SHIFT_C))) * Cell;
  float DirX = (UNIT_TO_SIGNED * HashUnit(More, 0U)) - 1.0F;
  float DirZ = (UNIT_TO_SIGNED * HashUnit(More, SHIFT_B)) - 1.0F;
  float Length = sqrtf((DirX * DirX) + (DirZ * DirZ));
  if (Length < MIN_DIRECTION) {
    DirX = 1.0F;
    DirZ = 0.0F;
    Length = 1.0F;
  }
  DirX /= Length;
  DirZ /= Length;
  int Count = Params->MinCount +
              (int)(HashUnit(More, SHIFT_C) * (float)(Params->MaxCount - Params->MinCount + 1));
  Count = (Count > Params->MaxCount) ? Params->MaxCount : Count;

  float Best = COAST_FLOOR;
  float Along = 0.0F;
  uint64_t Island = More;
  for (int Idx = 0; Idx < Count; Idx++) {
    Island = SplitMix64(Island);
    float Age = (Count > 1) ? (float)Idx / (float)(Count - 1) : 0.0F;
    float Shore = (Params->MaxRadius - ((Params->MaxRadius - Params->MinRadius) * Age)) *
                  (1.0F + (Params->Wobble * WobbleNoise));
    float CentreX = OriginX + (DirX * Along);
    float CentreZ = OriginZ + (DirZ * Along);
    Along += Params->Spacing * (SPACING_LOW + (SPACING_SPAN * HashUnit(Island, 0U)));
    float Dx = (float)X - CentreX;
    float Dz = (float)Z - CentreZ;
    float Distance = sqrtf((Dx * Dx) + (Dz * Dz));
    float Coast = 0.0F;
    if (Distance < Shore) {
      float Rest = 1.0F - (Distance / (BASE_DIAMETERS * Shore));
      Coast = Params->PeakFraction * Shore * ((Rest * Rest) - SHORE_LEVEL) /
              (1.0F - SHORE_LEVEL);
    } else {
      Coast = -(Distance - Shore) * Params->Flank;
    }
    Best = fmaxf(Best, Coast);
  }
  return Best;
}

static int FloorDiv(int Value, int Step) {
  int Quotient = Value / Step;
  if ((Value % Step != 0) && (Value < 0)) {
    Quotient--;
  }
  return Quotient;
}

static float HotspotIsland(const CoastState *State, int X, int Z,
                           uint64_t Seed, float Continent) {
  const HotspotParams *Params = &State->Hotspots;
  if (!Params->Enabled) {
    return COAST_FLOOR;
  }
  float Gate = GateWeight(Continent, Params->GateNone, Params->GateFull);
  if (Gate <= 0.0F) {
    return COAST_FLOOR;
  }
  float WobbleNoise =
      (Params->Wobble > 0.0F)
          ? (float)NoiseSampleGrad2D(State->Fields[COAST_FIELD_DETAIL], Seed,
                                     (int64_t)X * WOBBLE_SCALE,
                                     (int64_t)Z * WOBBLE_SCALE, 0.0, 0.0)
                .Value
          : 0.0F;
  int CellX = FloorDiv(X, Params->Cell);
  int CellZ = FloorDiv(Z, Params->Cell);
  float Best = COAST_FLOOR;
  for (int Dz = -1; Dz <= 1; Dz++) {
    for (int Dx = -1; Dx <= 1; Dx++) {
      Best = fmaxf(Best, HotspotChain(Params, CellX + Dx, CellZ + Dz, X, Z, Seed,
                                      WobbleNoise));
    }
  }
  return (Best > COAST_FLOOR) ? GateIsland(Best, Gate) : COAST_FLOOR;
}

bool CoastFeaturesLoaded(void) { return GetCoastState()->Loaded; }

float ApplyCoastFeatures(int X, int Z, uint64_t Seed, float ContinentCoast,
                         float *OutHotspotCoast) {
  const CoastState *State = GetCoastState();
  *OutHotspotCoast = COAST_FLOOR;
  if (!State->Loaded) {
    return ContinentCoast;
  }
  float DetailNoise = (fabsf(ContinentCoast) < State->Detail.Band)
                          ? FieldValue(State, COAST_FIELD_DETAIL, X, Z, Seed)
                          : 0.0F;
  float Coast = CoastDetail(State, X, Z, Seed, ContinentCoast, DetailNoise);
  Coast = fmaxf(Coast, NoiseIsland(State, COAST_FIELD_DEEP_ISLANDS,
                                   &State->DeepIslands, X, Z, Seed,
                                   ContinentCoast));
  Coast = fmaxf(Coast, NoiseIsland(State, COAST_FIELD_ARCHIPELAGO,
                                   &State->Archipelago, X, Z, Seed,
                                   ContinentCoast));
  float Hotspot = HotspotIsland(State, X, Z, Seed, ContinentCoast);
  *OutHotspotCoast = Hotspot;
  return fmaxf(Coast, Hotspot);
}
