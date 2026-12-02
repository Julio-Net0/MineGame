#include "world/relief.h"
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
  RELIEF_FIELD_MACRO = 0,
  RELIEF_FIELD_BELT,
  RELIEF_FIELD_SEGMENT,
  RELIEF_FIELD_MASSIF,
  RELIEF_FIELD_HILLS,
  RELIEF_FIELD_COUNT
} ReliefField;

enum {
  // Spacing in blocks of the grid ruggedness is evaluated on, and the
  // per-thread memo of its nodes.
  RUGGED_GRID_STEP = 64,
  RUGGED_MEMO_SLOTS = 256
};

typedef struct {
  // S at which the relief reaches full strength; it fades in from S = 0.
  float LandRamp;
  // r = x / sqrt(1 + x^2), x = MacroScale * macro noise: a soft clip, so the
  // ridges keep rounded crests instead of the plateaus a hard clamp leaves.
  float MacroScale;
  // Belts: smoothstep(BeltLow, BeltHigh, 1 - |belt noise|) to the power
  // BeltPower (a narrow core on wide foothill shoulders), cut into segments
  // by smoothstep(SegmentLow, SegmentHigh, segment noise).
  float BeltLow;
  float BeltHigh;
  int BeltPower;
  float SegmentLow;
  float SegmentHigh;
  // Isolated massifs: MassifWeight * smoothstep(MassifLow, MassifHigh, n).
  float MassifLow;
  float MassifHigh;
  float MassifWeight;
  // Coastal ranges: ruggedness rises by CoastalBias inside the band of S
  // [CoastalNear, CoastalFar], fading over a quarter of its width at each end.
  float CoastalBias;
  float CoastalNear;
  float CoastalFar;
  // Heights in blocks.
  float Uplift;
  float MountainHeight;
  float HillsLow;
  float HillsHigh;
  float CapStart;
  float CapRange;
  // Hotspot cone: IslandLift * the chain's S, at most IslandMaxLift blocks.
  float IslandLift;
  float IslandMaxLift;
  // Biome shim: erosion runs from FlatErosion (G = 0) to RuggedErosion
  // (G = 1); peaks-and-valleys reaches 0.7 (the peak band) at PeakHeight.
  float FlatErosion;
  float RuggedErosion;
  float PeakHeight;
} ReliefParams;

typedef struct {
  bool Loaded;
  ReliefParams Params;
  NoiseFieldDesc Descs[RELIEF_FIELD_COUNT];
  NoiseField Fields[RELIEF_FIELD_COUNT];
} ReliefState;

static const char *const FIELD_KEYS[RELIEF_FIELD_COUNT] = {
    "reliefMacro", "reliefBelt", "reliefSegment", "reliefMassif",
    "reliefHills"};

static const uint64_t FIELD_SALTS[RELIEF_FIELD_COUNT] = {
    0x4E11EF0000000001ULL, 0x4E11EF0000000002ULL, 0x4E11EF0000000003ULL,
    0x4E11EF0000000004ULL, 0x4E11EF0000000005ULL};

static ReliefState *GetReliefState(void) {
  static ReliefState SState;
  return &SState;
}

static void DefineFields(ReliefState *State) {
  for (int Field = 0; Field < RELIEF_FIELD_COUNT; Field++) {
    if (!NoiseFieldDefine(&State->Fields[Field], &State->Descs[Field],
                          FIELD_SALTS[Field])) {
      LogError("RELIEF: noise field table is full; field '%s' samples as 0",
               FIELD_KEYS[Field]);
    }
  }
}

void InitRelief(void) {
  const struct {
    int Octaves;
    float Wavelength;
  } DEFAULTS[RELIEF_FIELD_COUNT] = {
      {4, 3072.0F}, {3, 32000.0F}, {2, 40000.0F}, {2, 14000.0F}, {3, 640.0F}};
  ReliefState *State = GetReliefState();
  State->Loaded = false;
  for (int Field = 0; Field < RELIEF_FIELD_COUNT; Field++) {
    NoiseFieldDesc Desc = NoiseDefaultDesc();
    Desc.Kind = NOISE_KIND_GRADIENT;
    Desc.Fractal = NOISE_FRACTAL_FBM;
    Desc.Octaves = DEFAULTS[Field].Octaves;
    Desc.Frequency = 1.0F / DEFAULTS[Field].Wavelength;
    State->Descs[Field] = Desc;
    State->Fields[Field] = NOISE_FIELD_INVALID;
  }
  DefineFields(State);
}

void LoadReliefNoise(const char *FilePath) {
  ReliefState *State = GetReliefState();
  char *Content = ReadTextFile(FilePath);
  cJSON *Json = (Content != NULL) ? cJSON_Parse(Content) : NULL;
  free(Content);
  if (Json == NULL) {
    LogWarn("RELIEF: could not read %s, keeping default relief fields",
            FilePath);
    return;
  }
  for (int Field = 0; Field < RELIEF_FIELD_COUNT; Field++) {
    const cJSON *Item =
        cJSON_GetObjectItemCaseSensitive(Json, FIELD_KEYS[Field]);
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

static bool ParseRelief(const cJSON *Json, ReliefParams *Out) {
  const cJSON *Rugged = cJSON_GetObjectItemCaseSensitive(Json, "ruggedness");
  const cJSON *Heights = cJSON_GetObjectItemCaseSensitive(Json, "heights");
  const cJSON *Islands = cJSON_GetObjectItemCaseSensitive(Json, "islands");
  const cJSON *Shim = cJSON_GetObjectItemCaseSensitive(Json, "biomeShim");
  const float DEFAULT_FLAT_EROSION = 0.6F;
  const float DEFAULT_RUGGED_EROSION = -0.8F;
  *Out = (ReliefParams){
      .LandRamp = ReadNumber(Json, "landRamp", 0.0F),
      .MacroScale = ReadNumber(Json, "macroScale", 1.0F),
      .BeltLow = ReadNumber(Rugged, "beltLow", 0.0F),
      .BeltHigh = ReadNumber(Rugged, "beltHigh", 0.0F),
      .BeltPower = (int)ReadNumber(Rugged, "beltPower", 1.0F),
      .SegmentLow = ReadNumber(Rugged, "segmentLow", 0.0F),
      .SegmentHigh = ReadNumber(Rugged, "segmentHigh", 0.0F),
      .MassifLow = ReadNumber(Rugged, "massifLow", 0.0F),
      .MassifHigh = ReadNumber(Rugged, "massifHigh", 0.0F),
      .MassifWeight = ReadNumber(Rugged, "massifWeight", 0.0F),
      .CoastalBias = ReadNumber(Rugged, "coastalBias", 0.0F),
      .CoastalNear = ReadNumber(Rugged, "coastalNear", 0.0F),
      .CoastalFar = ReadNumber(Rugged, "coastalFar", 0.0F),
      .Uplift = ReadNumber(Heights, "uplift", 0.0F),
      .MountainHeight = ReadNumber(Heights, "mountain", 0.0F),
      .HillsLow = ReadNumber(Heights, "hillsLow", 0.0F),
      .HillsHigh = ReadNumber(Heights, "hillsHigh", 0.0F),
      .CapStart = ReadNumber(Heights, "capStart", 0.0F),
      .CapRange = ReadNumber(Heights, "capRange", 0.0F),
      .IslandLift = ReadNumber(Islands, "lift", 0.0F),
      .IslandMaxLift = ReadNumber(Islands, "maxLift", 0.0F),
      .FlatErosion = ReadNumber(Shim, "flatErosion", DEFAULT_FLAT_EROSION),
      .RuggedErosion = ReadNumber(Shim, "ruggedErosion", DEFAULT_RUGGED_EROSION),
      .PeakHeight = ReadNumber(Shim, "peakHeight", 0.0F)};
  return Out->LandRamp > 0.0F && Out->MacroScale > 0.0F &&
         Out->BeltHigh > Out->BeltLow && Out->BeltPower >= 1 &&
         Out->SegmentHigh > Out->SegmentLow &&
         Out->MassifHigh > Out->MassifLow && Out->MassifWeight >= 0.0F &&
         Out->CoastalBias >= 0.0F && Out->CoastalFar > Out->CoastalNear &&
         Out->CapStart > 0.0F && Out->CapRange > 0.0F &&
         Out->IslandLift >= 0.0F && Out->IslandMaxLift >= 0.0F &&
         Out->PeakHeight > 0.0F;
}

void LoadRelief(const char *FilePath) {
  ReliefState *State = GetReliefState();
  State->Loaded = false;
  char *Content = ReadTextFile(FilePath);
  cJSON *Json = (Content != NULL) ? cJSON_Parse(Content) : NULL;
  free(Content);
  if (Json == NULL) {
    LogError("RELIEF: could not read %s; land stays flat", FilePath);
    return;
  }
  bool Ok = ParseRelief(Json, &State->Params);
  cJSON_Delete(Json);
  if (!Ok) {
    LogError("RELIEF: %s rejected (landRamp, macroScale, capStart, capRange "
             "and peakHeight must be positive, beltPower at least 1, every "
             "low below its high, weights non-negative); land stays flat",
             FilePath);
    return;
  }
  State->Loaded = true;
  LogInfo("RELIEF: relief loaded from %s", FilePath);
}

bool ReliefLoaded(void) { return GetReliefState()->Loaded; }

static float Clamp01(float Value) { return fminf(fmaxf(Value, 0.0F), 1.0F); }

static float SmoothStep(float Low, float High, float Value) {
  const float SMOOTH_A = 3.0F;
  const float SMOOTH_B = 2.0F;
  float Unit = Clamp01((Value - Low) / (High - Low));
  return Unit * Unit * (SMOOTH_A - (SMOOTH_B * Unit));
}

static float FieldValue(const ReliefState *State, ReliefField Field, int X,
                        int Z, uint64_t Seed) {
  return (float)NoiseSampleGrad2D(State->Fields[Field], Seed, X, Z, 0.0, 0.0)
      .Value;
}

// Ruggedness at one node of the coarse grid: the belts (fold lines of a slow
// warped field, so they run long and bend) cut into segments, or a massif,
// whichever is higher.
static float RuggedNode(const ReliefState *State, int NodeX, int NodeZ,
                        uint64_t Seed) {
  const ReliefParams *Params = &State->Params;
  int X = NodeX * RUGGED_GRID_STEP;
  int Z = NodeZ * RUGGED_GRID_STEP;
  float Belt = 0.0F;
  float Segment = SmoothStep(Params->SegmentLow, Params->SegmentHigh,
                             FieldValue(State, RELIEF_FIELD_SEGMENT, X, Z, Seed));
  if (Segment > 0.0F) {
    float Fold = 1.0F - fabsf(FieldValue(State, RELIEF_FIELD_BELT, X, Z, Seed));
    float Profile = SmoothStep(Params->BeltLow, Params->BeltHigh, Fold);
    Belt = Segment;
    for (int Idx = 0; Idx < Params->BeltPower; Idx++) {
      Belt *= Profile;
    }
  }
  float Massif = 0.0F;
  if (Params->MassifWeight > 0.0F) {
    Massif = Params->MassifWeight *
             SmoothStep(Params->MassifLow, Params->MassifHigh,
                        FieldValue(State, RELIEF_FIELD_MASSIF, X, Z, Seed));
  }
  return fmaxf(Belt, Massif);
}

typedef struct {
  int X;
  int Z;
  uint64_t Seed;
  bool Valid;
  float Rugged;
} RuggedMemoEntry;

// Per-thread memo of grid nodes: a node serves every column of the four grid
// cells around it. Pure, so a hit returns exactly what a fresh evaluation
// would.
static float RuggedNodeCached(const ReliefState *State, int NodeX, int NodeZ,
                              uint64_t Seed) {
  static _Thread_local RuggedMemoEntry SMemo[RUGGED_MEMO_SLOTS];
  const unsigned int HALF_BITS = 32U;
  uint64_t Key = ((uint64_t)(uint32_t)NodeX << HALF_BITS) |
                 (uint64_t)(uint32_t)NodeZ;
  RuggedMemoEntry *Entry =
      &SMemo[SplitMix64(Key ^ Seed) % (uint64_t)RUGGED_MEMO_SLOTS];
  if (Entry->Valid && Entry->X == NodeX && Entry->Z == NodeZ &&
      Entry->Seed == Seed) {
    return Entry->Rugged;
  }
  float Rugged = RuggedNode(State, NodeX, NodeZ, Seed);
  *Entry = (RuggedMemoEntry){
      .X = NodeX, .Z = NodeZ, .Seed = Seed, .Valid = true, .Rugged = Rugged};
  return Rugged;
}

static int FloorDiv(int Value, int Step) {
  int Quotient = Value / Step;
  if ((Value % Step != 0) && (Value < 0)) {
    Quotient--;
  }
  return Quotient;
}

float SampleRuggedness(int X, int Z, uint64_t Seed) {
  const ReliefState *State = GetReliefState();
  if (!State->Loaded) {
    return 0.0F;
  }
  int NodeX = FloorDiv(X, RUGGED_GRID_STEP);
  int NodeZ = FloorDiv(Z, RUGGED_GRID_STEP);
  float Fx = (float)(X - (NodeX * RUGGED_GRID_STEP)) / (float)RUGGED_GRID_STEP;
  float Fz = (float)(Z - (NodeZ * RUGGED_GRID_STEP)) / (float)RUGGED_GRID_STEP;
  return ShapeBilinear(RuggedNodeCached(State, NodeX, NodeZ, Seed),
                       RuggedNodeCached(State, NodeX + 1, NodeZ, Seed),
                       RuggedNodeCached(State, NodeX, NodeZ + 1, Seed),
                       RuggedNodeCached(State, NodeX + 1, NodeZ + 1, Seed), Fx,
                       Fz);
}

// 1 inside [Near, Far], fading to 0 over a quarter of the band's width outside
// each end.
static float CoastalBand(const ReliefParams *Params, float Coast) {
  const float FADE_SHARE = 0.25F;
  float Fade = FADE_SHARE * (Params->CoastalFar - Params->CoastalNear);
  return SmoothStep(Params->CoastalNear - Fade, Params->CoastalNear, Coast) *
         (1.0F - SmoothStep(Params->CoastalFar, Params->CoastalFar + Fade, Coast));
}

ReliefSample SampleRelief(int X, int Z, uint64_t Seed, float Coast,
                          float HotspotCoast) {
  const ReliefState *State = GetReliefState();
  ReliefSample Sample = {0.0F, 0.0F, 0.0F, 0.0F};
  if (!State->Loaded || !(Coast > 0.0F)) {
    return Sample;
  }
  const ReliefParams *Params = &State->Params;
  float Land = SmoothStep(0.0F, Params->LandRamp, Coast);

  float Rugged = SampleRuggedness(X, Z, Seed);
  if (Params->CoastalBias > 0.0F) {
    Rugged += Params->CoastalBias * CoastalBand(Params, Coast);
  }
  Rugged = Clamp01(Rugged) * Land;

  float Stretched =
      Params->MacroScale * FieldValue(State, RELIEF_FIELD_MACRO, X, Z, Seed);
  float Macro = Stretched / sqrtf(1.0F + (Stretched * Stretched));
  float Square = Macro * Macro;
  const float HALF = 0.5F;
  float Mountainness = HALF * (Square + (Square * Square));
  float Mountain = Rugged * Mountainness;

  float HillsAmplitude =
      Params->HillsLow + ((Params->HillsHigh - Params->HillsLow) * Rugged);
  float Hills = 0.0F;
  if (HillsAmplitude > 0.0F) {
    Hills = HillsAmplitude * Land * (1.0F - Mountainness) *
            FieldValue(State, RELIEF_FIELD_HILLS, X, Z, Seed);
  }

  float Island = 0.0F;
  if (HotspotCoast > 0.0F && Params->IslandLift > 0.0F) {
    Island = fminf(Params->IslandLift * HotspotCoast, Params->IslandMaxLift);
  }

  Sample.Height = (Rugged * (Params->Uplift +
                             (Params->MountainHeight * Mountainness))) +
                  Hills + Island;
  Sample.Rugged = Rugged;
  Sample.Mountain = Mountain;
  Sample.Macro = Macro;
  return Sample;
}

float ReliefSoftCap(float Height) {
  const ReliefState *State = GetReliefState();
  if (!State->Loaded || Height <= State->Params.CapStart) {
    return Height;
  }
  float Over = Height - State->Params.CapStart;
  return State->Params.CapStart + (Over / (1.0F + (Over / State->Params.CapRange)));
}

float ReliefErosionAxis(const ReliefSample *Sample) {
  const ReliefParams *Params = &GetReliefState()->Params;
  return Params->FlatErosion +
         ((Params->RuggedErosion - Params->FlatErosion) * Sample->Rugged);
}

float ReliefPeaksValleysAxis(const ReliefSample *Sample) {
  // -1 at sea level, the peak band's floor (0.7) at PeakHeight.
  const float PEAK_BAND = 1.7F;
  const ReliefState *State = GetReliefState();
  if (!State->Loaded) {
    return -1.0F;
  }
  float Pv = -1.0F + (PEAK_BAND * Sample->Height / State->Params.PeakHeight);
  return fminf(fmaxf(Pv, -1.0F), 1.0F);
}
