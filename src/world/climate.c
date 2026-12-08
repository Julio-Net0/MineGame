#include "world/climate.h"
#include "core/fileio.h"
#include "core/hash.h"
#include "core/log.h"
#include "core/noise.h"
#include "core/noise_cdf.h"
#include "core/noise_grad.h"
#include "third_party/cJSON.h"
#include "world/terrain_shape.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef enum {
  CLIMATE_FIELD_TEMPERATURE = 0,
  CLIMATE_FIELD_HUMIDITY,
  CLIMATE_FIELD_VARIANT,
  CLIMATE_FIELD_SEA,
  CLIMATE_FIELD_EDGE_X,
  CLIMATE_FIELD_EDGE_Z,
  CLIMATE_FIELD_COUNT
} ClimateField;

enum {
  // Fields mapped through a CDF table: temperature, humidity, variant and
  // the sea surface temperature.
  CLIMATE_UNIT_FIELDS = 4,
  RAIN_MAX_SAMPLES = 8,
  RAIN_MEMO_SLOTS = 256,
  // Rain shadow node spacing in blocks when the params file sets none.
  RAIN_DEFAULT_GRID_STEP = 128
};

// Each field is its own salted instance, so no two axes sample correlated
// noise. The edge warp uses one description for both of its components.
static const uint64_t FIELD_SALTS[CLIMATE_FIELD_COUNT] = {
    0xC11A7E0000000011ULL, 0xC11A7E0000000012ULL, 0xC11A7E0000000013ULL,
    0xC11A7E0000000016ULL, 0xC11A7E0000000014ULL, 0xC11A7E0000000015ULL};

static const char *const NOISE_KEYS[CLIMATE_UNIT_FIELDS + 1] = {
    "temperatureNoise", "humidityNoise", "variantNoise", "seaTemperatureNoise",
    "edgeNoise"};

static const char *const CDF_KEYS[CLIMATE_UNIT_FIELDS] = {
    "temperatureCdf", "humidityCdf", "variantCdf", "seaTemperatureCdf"};

static const uint64_t DITHER_SALT = 0xD17E400000000001ULL;

typedef struct {
  bool On;
  int GridStep;
  float WindX;
  float WindZ;
  int Count;
  float Distances[RAIN_MAX_SAMPLES];
  // Upwind sample offsets in blocks, whole lattice steps, from the distances
  // and the wind direction at load.
  int OffsetX[RAIN_MAX_SAMPLES];
  int OffsetZ[RAIN_MAX_SAMPLES];
  // The shadow rises from 0 to Strength as the highest upwind ground climbs
  // from Low to High blocks above the node's own.
  float Low;
  float High;
  float Strength;
} RainShadowParams;

typedef struct {
  NoiseFieldDesc Descs[CLIMATE_FIELD_COUNT];
  NoiseField Fields[CLIMATE_FIELD_COUNT];
  NoiseCdfTable Cdfs[CLIMATE_UNIT_FIELDS];
  bool HasCdf[CLIMATE_UNIT_FIELDS];
  char CdfPaths[CLIMATE_UNIT_FIELDS][FILEIO_MAX_PATH];
  // Edge warp displacement in blocks, and the dither added to each unit axis.
  float EdgeAmplitude;
  float Dither;
  float Lapse;
  float LapseStart;
  // Humidity is scaled by 1 - Dry * smoothstep(Near, Far, coast distance).
  float ContinentalDry;
  float ContinentalNear;
  float ContinentalFar;
  // Offshore, temperature blends from the land field to the slower sea surface
  // field by smoothstep(SeaNear, SeaFar, distance from the coast), so the ocean
  // bands are broad instead of the land climate's blobs.
  float SeaNear;
  float SeaFar;
  RainShadowParams Rain;
} ClimateState;

static ClimateState *GetClimateState(void) {
  static ClimateState SState;
  return &SState;
}

static NoiseFieldDesc GradientDesc(int Wavelength, int Octaves) {
  NoiseFieldDesc Desc = NoiseDefaultDesc();
  Desc.Kind = NOISE_KIND_GRADIENT;
  Desc.Fractal = NOISE_FRACTAL_FBM;
  Desc.Octaves = Octaves;
  Desc.Wavelength = Wavelength;
  Desc.Frequency = 1.0F / (float)Wavelength;
  return Desc;
}

static void DefineFields(ClimateState *State) {
  for (int Field = 0; Field < CLIMATE_FIELD_COUNT; Field++) {
    if (!NoiseFieldDefine(&State->Fields[Field], &State->Descs[Field],
                          FIELD_SALTS[Field])) {
      LogError("CLIMATE: noise field table is full; a climate field is flat");
    }
  }
}

static int RoundToLattice(double Blocks) {
  const double HALF = 0.5;
  double Steps = Blocks / (double)SHAPE_LATTICE_STEP;
  return (int)NoiseFloorToInt(Steps + HALF) * SHAPE_LATTICE_STEP;
}

static void ResolveRainOffsets(RainShadowParams *Rain) {
  double Length = sqrt(((double)Rain->WindX * (double)Rain->WindX) +
                       ((double)Rain->WindZ * (double)Rain->WindZ));
  double Ux = (Length > 0.0) ? (double)Rain->WindX / Length : 1.0;
  double Uz = (Length > 0.0) ? (double)Rain->WindZ / Length : 0.0;
  for (int Idx = 0; Idx < Rain->Count; Idx++) {
    // Upwind: against the direction the wind blows.
    Rain->OffsetX[Idx] = RoundToLattice(-Ux * (double)Rain->Distances[Idx]);
    Rain->OffsetZ[Idx] = RoundToLattice(-Uz * (double)Rain->Distances[Idx]);
  }
}

void ClimateInit(void) {
  const int TEMPERATURE_WAVELENGTH = 10240;
  const int HUMIDITY_WAVELENGTH = 9216;
  const int VARIANT_WAVELENGTH = 4096;
  const int SEA_WAVELENGTH = 40960;
  const int EDGE_WAVELENGTH = 512;
  const int MACRO_OCTAVES = 3;
  const int VARIANT_OCTAVES = 2;
  const float SEA_FAR = 2000.0F;
  ClimateState *State = GetClimateState();
  memset(State, 0, sizeof(*State));
  for (int Field = 0; Field < CLIMATE_FIELD_COUNT; Field++) {
    State->Fields[Field] = NOISE_FIELD_INVALID;
  }
  State->Descs[CLIMATE_FIELD_TEMPERATURE] =
      GradientDesc(TEMPERATURE_WAVELENGTH, MACRO_OCTAVES);
  State->Descs[CLIMATE_FIELD_HUMIDITY] =
      GradientDesc(HUMIDITY_WAVELENGTH, MACRO_OCTAVES);
  State->Descs[CLIMATE_FIELD_VARIANT] =
      GradientDesc(VARIANT_WAVELENGTH, VARIANT_OCTAVES);
  State->Descs[CLIMATE_FIELD_SEA] =
      GradientDesc(SEA_WAVELENGTH, VARIANT_OCTAVES);
  State->SeaNear = 0.0F;
  State->SeaFar = SEA_FAR;
  State->Descs[CLIMATE_FIELD_EDGE_X] =
      GradientDesc(EDGE_WAVELENGTH, MACRO_OCTAVES);
  State->Descs[CLIMATE_FIELD_EDGE_Z] = State->Descs[CLIMATE_FIELD_EDGE_X];
  State->Rain = (RainShadowParams){.On = false, .GridStep = RAIN_DEFAULT_GRID_STEP, .Count = 0};
  DefineFields(State);
}

static float ReadNumber(const cJSON *Object, const char *Key, float Fallback) {
  const cJSON *Item = cJSON_GetObjectItemCaseSensitive(Object, Key);
  return (cJSON_IsNumber(Item) != 0) ? (float)Item->valuedouble : Fallback;
}

static bool ParseRainShadow(const cJSON *Node, RainShadowParams *Rain) {
  if (cJSON_IsObject(Node) == 0) {
    return true;
  }
  Rain->On = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(Node, "enabled")) != 0;
  Rain->GridStep = (int)ReadNumber(Node, "gridStep", (float)Rain->GridStep);
  const cJSON *Wind = cJSON_GetObjectItemCaseSensitive(Node, "wind");
  if (cJSON_IsArray(Wind) != 0 && cJSON_GetArraySize(Wind) == 2) {
    Rain->WindX = (float)cJSON_GetArrayItem(Wind, 0)->valuedouble;
    Rain->WindZ = (float)cJSON_GetArrayItem(Wind, 1)->valuedouble;
  }
  const cJSON *Distances = cJSON_GetObjectItemCaseSensitive(Node, "distances");
  if (cJSON_IsArray(Distances) != 0) {
    int Count = cJSON_GetArraySize(Distances);
    if (Count < 1 || Count > RAIN_MAX_SAMPLES) {
      return false;
    }
    Rain->Count = Count;
    for (int Idx = 0; Idx < Count; Idx++) {
      Rain->Distances[Idx] =
          (float)cJSON_GetArrayItem(Distances, Idx)->valuedouble;
    }
  }
  Rain->Low = ReadNumber(Node, "low", Rain->Low);
  Rain->High = ReadNumber(Node, "high", Rain->High);
  Rain->Strength = ReadNumber(Node, "strength", Rain->Strength);
  ResolveRainOffsets(Rain);
  bool GridOk = Rain->GridStep >= SHAPE_LATTICE_STEP &&
                Rain->GridStep % SHAPE_LATTICE_STEP == 0;
  return !Rain->On || (GridOk && Rain->Count > 0 && Rain->High > Rain->Low &&
                       Rain->Strength >= 0.0F && Rain->Strength <= 1.0F &&
                       (Rain->WindX != 0.0F || Rain->WindZ != 0.0F));
}

static void LoadCdfs(ClimateState *State, const char *FilePath) {
  for (int Axis = 0; Axis < CLIMATE_UNIT_FIELDS; Axis++) {
    State->HasCdf[Axis] = false;
    if (State->CdfPaths[Axis][0] == '\0') {
      continue;
    }
    State->HasCdf[Axis] = NoiseCdfReadJson(
        &State->Cdfs[Axis], &State->Descs[Axis], State->CdfPaths[Axis]);
    if (!State->HasCdf[Axis]) {
      LogError("CLIMATE: no usable %s at %s (from %s); that axis maps its raw "
               "value linearly",
               CDF_KEYS[Axis], State->CdfPaths[Axis], FilePath);
    }
  }
}

void ClimateLoad(const cJSON *Root, const char *FilePath) {
  ClimateState *State = GetClimateState();
  for (int Axis = 0; Axis <= CLIMATE_UNIT_FIELDS; Axis++) {
    const cJSON *Item = cJSON_GetObjectItemCaseSensitive(Root, NOISE_KEYS[Axis]);
    if (cJSON_IsObject(Item) != 0) {
      ReadNoiseFieldDesc(Item, &State->Descs[Axis], FilePath);
    }
  }
  State->Descs[CLIMATE_FIELD_EDGE_Z] = State->Descs[CLIMATE_FIELD_EDGE_X];
  for (int Axis = 0; Axis < CLIMATE_UNIT_FIELDS; Axis++) {
    if (State->Descs[Axis].Kind != NOISE_KIND_GRADIENT) {
      LogError("CLIMATE: %s in %s must be a gradient field", NOISE_KEYS[Axis],
               FilePath);
    }
  }

  const cJSON *Node = cJSON_GetObjectItemCaseSensitive(Root, "climate");
  if (cJSON_IsObject(Node) != 0) {
    for (int Axis = 0; Axis < CLIMATE_UNIT_FIELDS; Axis++) {
      const cJSON *Path = cJSON_GetObjectItemCaseSensitive(Node, CDF_KEYS[Axis]);
      if (cJSON_IsString(Path) != 0) {
        (void)snprintf(State->CdfPaths[Axis], sizeof(State->CdfPaths[Axis]),
                       "%s", Path->valuestring);
      }
    }
    State->EdgeAmplitude = ReadNumber(Node, "edgeAmplitude", State->EdgeAmplitude);
    State->Dither = ReadNumber(Node, "dither", State->Dither);
    State->Lapse = ReadNumber(Node, "lapse", State->Lapse);
    State->LapseStart = ReadNumber(Node, "lapseStart", State->LapseStart);
    const cJSON *Continental =
        cJSON_GetObjectItemCaseSensitive(Node, "continentality");
    State->ContinentalDry = ReadNumber(Continental, "dry", State->ContinentalDry);
    State->ContinentalNear =
        ReadNumber(Continental, "near", State->ContinentalNear);
    State->ContinentalFar = ReadNumber(Continental, "far", State->ContinentalFar);
    const cJSON *Sea = cJSON_GetObjectItemCaseSensitive(Node, "sea");
    State->SeaNear = ReadNumber(Sea, "near", State->SeaNear);
    State->SeaFar = ReadNumber(Sea, "far", State->SeaFar);
    RainShadowParams Rain = State->Rain;
    if (ParseRainShadow(cJSON_GetObjectItemCaseSensitive(Node, "rainShadow"),
                        &Rain)) {
      State->Rain = Rain;
    } else {
      LogError("CLIMATE: %s rainShadow needs 1..%d distances, high above low, "
               "strength in [0, 1], a wind vector and a grid step of whole "
               "lattice cells; the rain shadow stays off",
               FilePath, RAIN_MAX_SAMPLES);
      State->Rain.On = false;
    }
  }
  if (!(State->ContinentalFar > State->ContinentalNear) ||
      State->ContinentalDry < 0.0F || State->ContinentalDry > 1.0F) {
    LogError("CLIMATE: %s continentality needs far above near and dry in "
             "[0, 1]; continentality is off",
             FilePath);
    State->ContinentalDry = 0.0F;
    State->ContinentalFar = State->ContinentalNear + 1.0F;
  }
  if (!(State->SeaFar > State->SeaNear)) {
    LogError("CLIMATE: %s sea needs far above near; the ocean keeps the land "
             "temperature",
             FilePath);
    State->SeaNear = (float)INT32_MAX;
    State->SeaFar = State->SeaNear + 1.0F;
  }
  DefineFields(State);
  LoadCdfs(State, FilePath);
  LogInfo("CLIMATE: T %d / H %d / variant %d / sea %d blocks, edge warp %.0f, "
          "lapse %.4f from %.0f, continental dry %.2f, rain shadow %s",
          State->Descs[CLIMATE_FIELD_TEMPERATURE].Wavelength,
          State->Descs[CLIMATE_FIELD_HUMIDITY].Wavelength,
          State->Descs[CLIMATE_FIELD_VARIANT].Wavelength,
          State->Descs[CLIMATE_FIELD_SEA].Wavelength,
          (double)State->EdgeAmplitude, (double)State->Lapse,
          (double)State->LapseStart, (double)State->ContinentalDry,
          State->Rain.On ? "on" : "off");
}

static float Clamp01(float Value) { return fminf(fmaxf(Value, 0.0F), 1.0F); }

static float SmoothStep(float Low, float High, float Value) {
  const float SMOOTH_A = 3.0F;
  const float SMOOTH_B = 2.0F;
  float Unit = Clamp01((Value - Low) / (High - Low));
  return Unit * Unit * (SMOOTH_A - (SMOOTH_B * Unit));
}

static float UnitAxis(const ClimateState *State, ClimateField Field, int X,
                      int Z, double OffsetX, double OffsetZ, uint64_t Seed) {
  double Raw =
      NoiseSampleGrad2D(State->Fields[Field], Seed, X, Z, OffsetX, OffsetZ).Value;
  if (State->HasCdf[Field]) {
    return (float)NoiseCdfToUniform(&State->Cdfs[Field], Raw);
  }
  const double HALF = 0.5;
  return Clamp01((float)((Raw + 1.0) * HALF));
}

// ---- Rain shadow -------------------------------------------------------------

static float PreRiverHeight(int X, int Z, uint64_t Seed) {
  float Base = 0.0F;
  float Coast = 0.0F;
  EvaluatePreRiverColumn(X, Z, Seed, &Base, &Coast);
  return fmaxf(Base, 0.0F);
}

static float RainNode(const ClimateState *State, int NodeX, int NodeZ,
                      uint64_t Seed) {
  const RainShadowParams *Rain = &State->Rain;
  int X = NodeX * Rain->GridStep;
  int Z = NodeZ * Rain->GridStep;
  float Own = PreRiverHeight(X, Z, Seed);
  float Barrier = 0.0F;
  for (int Idx = 0; Idx < Rain->Count; Idx++) {
    float Upwind =
        PreRiverHeight(X + Rain->OffsetX[Idx], Z + Rain->OffsetZ[Idx], Seed);
    Barrier = fmaxf(Barrier, Upwind - Own);
  }
  return Rain->Strength * SmoothStep(Rain->Low, Rain->High, Barrier);
}

typedef struct {
  int X;
  int Z;
  uint64_t Seed;
  bool Valid;
  float Shadow;
} RainMemoEntry;

// Per-thread memo of shadow nodes; each serves the GridStep^2 columns of the
// four cells around it. Pure, so a hit returns what a fresh evaluation would.
static float RainNodeCached(const ClimateState *State, int NodeX, int NodeZ,
                            uint64_t Seed) {
  static _Thread_local RainMemoEntry SMemo[RAIN_MEMO_SLOTS];
  const unsigned int HALF_BITS = 32U;
  uint64_t Key = ((uint64_t)(uint32_t)NodeX << HALF_BITS) |
                 (uint64_t)(uint32_t)NodeZ;
  RainMemoEntry *Entry =
      &SMemo[SplitMix64(Key ^ Seed) % (uint64_t)RAIN_MEMO_SLOTS];
  if (Entry->Valid && Entry->X == NodeX && Entry->Z == NodeZ &&
      Entry->Seed == Seed) {
    return Entry->Shadow;
  }
  float Shadow = RainNode(State, NodeX, NodeZ, Seed);
  *Entry = (RainMemoEntry){
      .X = NodeX, .Z = NodeZ, .Seed = Seed, .Valid = true, .Shadow = Shadow};
  return Shadow;
}

static int FloorDivInt(int Value, int Step) {
  int Quotient = Value / Step;
  if ((Value % Step != 0) && (Value < 0)) {
    Quotient--;
  }
  return Quotient;
}

float ClimateRainShadow(int X, int Z, uint64_t Seed) {
  const ClimateState *State = GetClimateState();
  if (!State->Rain.On) {
    return 0.0F;
  }
  int Step = State->Rain.GridStep;
  int NodeX = FloorDivInt(X, Step);
  int NodeZ = FloorDivInt(Z, Step);
  float Fx = (float)(X - (NodeX * Step)) / (float)Step;
  float Fz = (float)(Z - (NodeZ * Step)) / (float)Step;
  return ShapeBilinear(RainNodeCached(State, NodeX, NodeZ, Seed),
                       RainNodeCached(State, NodeX + 1, NodeZ, Seed),
                       RainNodeCached(State, NodeX, NodeZ + 1, Seed),
                       RainNodeCached(State, NodeX + 1, NodeZ + 1, Seed), Fx,
                       Fz);
}

bool ClimateRainShadowOn(void) { return GetClimateState()->Rain.On; }

float ClimateLapseDrop(float Height) {
  const ClimateState *State = GetClimateState();
  return State->Lapse * fmaxf(0.0F, Height - State->LapseStart);
}

float ClimateRainShadowMax(void) {
  const ClimateState *State = GetClimateState();
  return State->Rain.On ? State->Rain.Strength : 0.0F;
}

// ---- Climate -----------------------------------------------------------------

// Three values in [-1, 1] from one hash of the column.
static void DitherAt(int X, int Z, uint64_t Seed, float Out[3]) {
  const unsigned int HALF_BITS = 32U;
  const unsigned int CHUNK_BITS = 21U;
  const uint64_t CHUNK_MASK = (1ULL << CHUNK_BITS) - 1ULL;
  const float CHUNK_SCALE = 2.0F / (float)CHUNK_MASK;
  uint64_t Key = ((uint64_t)(uint32_t)X << HALF_BITS) | (uint64_t)(uint32_t)Z;
  uint64_t Hash = SplitMix64(Key ^ Seed ^ DITHER_SALT);
  for (int Idx = 0; Idx < 3; Idx++) {
    uint64_t Bits = (Hash >> (CHUNK_BITS * (unsigned int)Idx)) & CHUNK_MASK;
    Out[Idx] = ((float)Bits * CHUNK_SCALE) - 1.0F;
  }
}

static ClimateSample ClimateWithShadow(int X, int Z, float Height, float Coast,
                                       bool Dither, bool Shadow, uint64_t Seed) {
  const ClimateState *State = GetClimateState();
  double WarpX = 0.0;
  double WarpZ = 0.0;
  if (State->EdgeAmplitude > 0.0F) {
    WarpX = (double)State->EdgeAmplitude *
            NoiseSampleGrad2D(State->Fields[CLIMATE_FIELD_EDGE_X], Seed, X, Z,
                              0.0, 0.0)
                .Value;
    WarpZ = (double)State->EdgeAmplitude *
            NoiseSampleGrad2D(State->Fields[CLIMATE_FIELD_EDGE_Z], Seed, X, Z,
                              0.0, 0.0)
                .Value;
  }
  float Temperature =
      UnitAxis(State, CLIMATE_FIELD_TEMPERATURE, X, Z, WarpX, WarpZ, Seed);
  // The continent's own coast distance, not Coast: island shores would pull
  // the land temperature into the open sea in steps.
  float SeaWeight = SmoothStep(State->SeaNear, State->SeaFar,
                               -SampleContinentCoast(X, Z, Seed));
  if (SeaWeight > 0.0F) {
    float Sea = UnitAxis(State, CLIMATE_FIELD_SEA, X, Z, WarpX, WarpZ, Seed);
    Temperature += SeaWeight * (Sea - Temperature);
  }
  float Humidity =
      UnitAxis(State, CLIMATE_FIELD_HUMIDITY, X, Z, WarpX, WarpZ, Seed);
  float Variant =
      UnitAxis(State, CLIMATE_FIELD_VARIANT, X, Z, WarpX, WarpZ, Seed);
  if (Dither && State->Dither > 0.0F) {
    float Offsets[3];
    DitherAt(X, Z, Seed, Offsets);
    Temperature += State->Dither * Offsets[0];
    Humidity += State->Dither * Offsets[1];
    Variant += State->Dither * Offsets[2];
  }

  Temperature -= State->Lapse * fmaxf(0.0F, Height - State->LapseStart);
  Humidity *= 1.0F - (State->ContinentalDry *
                      SmoothStep(State->ContinentalNear, State->ContinentalFar,
                                 Coast));
  if (Shadow && State->Rain.On && Coast > 0.0F) {
    Humidity *= 1.0F - ClimateRainShadow(X, Z, Seed);
  }
  return (ClimateSample){.Temperature = Clamp01(Temperature),
                         .Humidity = Clamp01(Humidity),
                         .Variant = Clamp01(Variant)};
}

ClimateSample ClimateAt(int X, int Z, float Height, float Coast, bool Dither,
                        uint64_t Seed) {
  return ClimateWithShadow(X, Z, Height, Coast, Dither, true, Seed);
}

ClimateSample ClimateAtUnshadowed(int X, int Z, float Height, float Coast,
                                  bool Dither, uint64_t Seed) {
  return ClimateWithShadow(X, Z, Height, Coast, Dither, false, Seed);
}
