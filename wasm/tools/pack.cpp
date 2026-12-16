// Packs an exported 64klang3 song (64k2Patch.h + 64k2Song.h from Export Patch / Export Song) into one binary file
// the wasm player loads at runtime. Built and run by wasm/build.sh. Header include dir is passed with -I.
// Layout (little endian): "K64S", u32 const1Offset, u32 const2Offset, u32 maxOffset, u32 patchBytes, u32 songBytes,
//                         patch WORDs (SynthNodes), song bytes (SynthStream, still delta-encoded).
#include <cstdio>
#include <cstdint>
typedef uint32_t DWORD; typedef uint16_t WORD; typedef uint8_t BYTE;
#define INCLUDE_NODES
#include "64k2Patch.h"
#include "64k2Song.h"

int main(int argc, char** argv)
{
	FILE* f = fopen(argc > 1 ? argv[1] : "song.k64", "wb");
	if (!f) return 1;
	uint32_t h[5] = { SynthMonoConstantOffset, SynthStereoConstantOffset, SynthMaxOffset,
	                  (uint32_t)sizeof(SynthNodes), (uint32_t)sizeof(SynthStream) };
	fwrite("K64S", 1, 4, f);
	fwrite(h, 4, 5, f);
	fwrite(SynthNodes, 1, sizeof(SynthNodes), f);
	fwrite(SynthStream, 1, sizeof(SynthStream), f);
	fclose(f);
	printf("patch %u bytes, song %u bytes, offsets %u/%u/%u\n", h[3], h[4], h[0], h[1], h[2]);
	return 0;
}
