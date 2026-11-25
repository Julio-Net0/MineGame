#include "automation/skylight_map.h"

#include "core/fileio.h"
#include "third_party/png_write.h"
#include "world/chunk.h"
#include "world/sky_light.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  RGB_CHANNELS = 3,
  MAX_MAP_RADIUS = 512,
  // Colour ramps: Base + Light * Scale per channel, clamped to 255.
  CHANNEL_MAX = 255,
  GREY_SCALE = 17,
  TINT_BASE = 20,
  TINT_SCALE = 15,
  OPAQUE_R = 92,
  OPAQUE_G = 64,
  OPAQUE_B = 40,
  UNLOADED_R = 60,
  UNLOADED_G = 0,
  UNLOADED_B = 0,
  // A column whose loaded chunks hold no opaque block at all.
  OPEN_COLUMN_B = 120
};

typedef struct {
  unsigned char R;
  unsigned char G;
  unsigned char B;
} MapColor;

static int FloorDiv(int Value) {
  int Quotient = Value / CHUNK_SIZE;
  if ((Value % CHUNK_SIZE) != 0 && Value < 0) {
    Quotient--;
  }
  return Quotient;
}

static unsigned char Ramp(int Base, int Scale, unsigned Light) {
  int Value = Base + (Scale * (int)Light);
  return (unsigned char)((Value > CHANNEL_MAX) ? CHANNEL_MAX : Value);
}

static const Chunk *LoadedChunkAt(World *WorldVal, int X, int Y, int Z) {
  const Chunk *ChunkVal = GetChunkFromWorld(WorldVal, FloorDiv(X), FloorDiv(Y), FloorDiv(Z));
  return (ChunkVal != (const Chunk *)0 && ChunkVal->IsGenerated && ChunkVal->SkyLightReady)
             ? ChunkVal
             : (const Chunk *)0;
}

static BlockID BlockIn(const Chunk *ChunkVal, int X, int Y, int Z) {
  return ChunkGetLocal(ChunkVal, X - (ChunkVal->ChunkX * CHUNK_SIZE),
                       Y - (ChunkVal->ChunkY * CHUNK_SIZE),
                       Z - (ChunkVal->ChunkZ * CHUNK_SIZE));
}

// The colour of one cell: its light on a ramp chosen by what it holds.
static MapColor CellColor(World *WorldVal, int X, int Y, int Z) {
  const Chunk *ChunkVal = LoadedChunkAt(WorldVal, X, Y, Z);
  if (ChunkVal == (const Chunk *)0) {
    return (MapColor){UNLOADED_R, UNLOADED_G, UNLOADED_B};
  }
  unsigned Opacity = SkyLightOpacity(BlockIn(ChunkVal, X, Y, Z));
  unsigned Light = GetSkyLightFromWorld(WorldVal, X, Y, Z);
  if (Opacity >= SKY_LIGHT_OPACITY_OPAQUE) {
    return (MapColor){OPAQUE_R, OPAQUE_G, OPAQUE_B};
  }
  if (Opacity == SKY_LIGHT_OPACITY_FLUID) {
    return (MapColor){0, Ramp(0, TINT_SCALE / 2, Light), Ramp(TINT_BASE, TINT_SCALE, Light)};
  }
  if (Opacity == SKY_LIGHT_OPACITY_SEE_THROUGH) {
    return (MapColor){0, Ramp(TINT_BASE, TINT_SCALE, Light), 0};
  }
  unsigned char Grey = Ramp(0, GREY_SCALE, Light);
  return (MapColor){Grey, Grey, Grey};
}

// Over the highest opaque block of the loaded column: the light of the cell
// above it, on the ramp of what that cell holds.
static MapColor GroundColor(World *WorldVal, int X, int Z, int TopY, int BottomY) {
  for (int Y = TopY; Y >= BottomY; Y--) {
    const Chunk *ChunkVal = LoadedChunkAt(WorldVal, X, Y, Z);
    if (ChunkVal == (const Chunk *)0) {
      continue;
    }
    if (SkyLightOpacity(BlockIn(ChunkVal, X, Y, Z)) >= SKY_LIGHT_OPACITY_OPAQUE) {
      return CellColor(WorldVal, X, Y + 1, Z);
    }
  }
  return (MapColor){0, 0, OPEN_COLUMN_B};
}

static void Put(unsigned char *Pixels, int Width, int Px, int Py, MapColor Color) {
  size_t Offset = (((size_t)Py * (size_t)Width) + (size_t)Px) * RGB_CHANNELS;
  Pixels[Offset] = Color.R;
  Pixels[Offset + 1] = Color.G;
  Pixels[Offset + 2] = Color.B;
}

static bool WriteMap(const char *OutDir, const char *Name, const char *Suffix,
                     int Size, const unsigned char *Pixels) {
  char Path[FILEIO_MAX_PATH];
  int Written = snprintf(Path, sizeof(Path), "%s/%s_%s.png", OutDir, Name, Suffix);
  if (Written < 0 || (size_t)Written >= sizeof(Path)) {
    return false;
  }
  return StbWritePng(Path, Size, Size, RGB_CHANNELS, Pixels, Size * RGB_CHANNELS);
}

// The highest block any loaded chunk of the area can hold: the top of the
// highest loaded layer over its columns.
static int AreaTop(World *WorldVal, int CenterX, int CenterZ, int Radius) {
  int Top = 0;
  bool Any = false;
  for (int Cx = FloorDiv(CenterX - Radius); Cx <= FloorDiv(CenterX + Radius - 1); Cx++) {
    for (int Cz = FloorDiv(CenterZ - Radius); Cz <= FloorDiv(CenterZ + Radius - 1); Cz++) {
      int Layer = 0;
      if (WorldGetLoadedColumnTop(WorldVal, Cx, Cz, &Layer) && (!Any || Layer > Top)) {
        Top = Layer;
        Any = true;
      }
    }
  }
  return Any ? (Top * CHUNK_SIZE) + CHUNK_SIZE - 1 : 0;
}

bool SkyLightMapWrite(World *WorldVal, const char *OutDir, const char *Name,
                      int CenterX, int CenterY, int CenterZ, int Radius,
                      char *Reason, int ReasonSize) {
  if (Radius <= 0 || Radius > MAX_MAP_RADIUS) {
    (void)snprintf(Reason, (size_t)ReasonSize, "map radius must be 1..%d",
                   MAX_MAP_RADIUS);
    return false;
  }
  int Size = 2 * Radius;
  unsigned char *Pixels = (unsigned char *)malloc((size_t)Size * (size_t)Size * RGB_CHANNELS);
  if (Pixels == (unsigned char *)0) {
    (void)snprintf(Reason, (size_t)ReasonSize, "out of memory for a %dx%d map", Size, Size);
    return false;
  }
  int Top = AreaTop(WorldVal, CenterX, CenterZ, Radius);
  int Bottom = CenterY - Radius;
  for (int Pz = 0; Pz < Size; Pz++) {
    for (int Px = 0; Px < Size; Px++) {
      Put(Pixels, Size, Px, Pz,
          GroundColor(WorldVal, CenterX - Radius + Px, CenterZ - Radius + Pz, Top, Bottom));
    }
  }
  bool Ok = WriteMap(OutDir, Name, "top", Size, Pixels);
  for (int Axis = 0; Axis < 2 && Ok; Axis++) {
    for (int Py = 0; Py < Size; Py++) {
      int Y = CenterY + Radius - 1 - Py;
      for (int Pa = 0; Pa < Size; Pa++) {
        int A = Pa - Radius;
        MapColor Color = (Axis == 0) ? CellColor(WorldVal, CenterX + A, Y, CenterZ)
                                     : CellColor(WorldVal, CenterX, Y, CenterZ + A);
        Put(Pixels, Size, Pa, Py, Color);
      }
    }
    Ok = WriteMap(OutDir, Name, (Axis == 0) ? "section_x" : "section_z", Size, Pixels);
  }
  free(Pixels);
  if (!Ok) {
    (void)snprintf(Reason, (size_t)ReasonSize, "cannot write %s maps to %s", Name, OutDir);
  }
  return Ok;
}
