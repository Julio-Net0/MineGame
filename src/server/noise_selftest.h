#ifndef SERVER_NOISE_SELFTEST_H
#define SERVER_NOISE_SELFTEST_H

#include <stdbool.h>

// Checks the worldgen v2 noise toolkit (gradient simplex, warp, eroder):
// known-answer values pinned bit for bit, determinism, analytic against
// numeric gradients, output bounds, and full precision at +-1e6 and +-3e7
// blocks. Logs "NOISE_TEST: ok ..." per check and stops at the first
// "NOISE_TEST: FAIL ...". Needs no world; defines a few scratch noise fields.
bool RunNoiseChecks(void);

// --test-noise: RunNoiseChecks, then a round trip of the CDF quantile table
// (build, JSON write and read, source mismatch rejected, fresh samples
// uniform), then the ns/sample bench of every primitive.
bool RunNoiseSelfTest(void);

// --noise-cdf: measures the field described by the JSON object in DescPath over
// many seeds and writes its quantile table to OutPath. "file.json#key" reads
// the field object under key (for example noise.json#continent).
bool RunNoiseCdfBuilder(const char *DescPath, const char *OutPath);

#endif
