// Native reference renderer for the equivalence test: the 64klang3 engine compiled for the host CPU with the song built in,
// rendering with the same loop as src/k64w.cpp (ProcessStream per frame, then FrameSize ticks of the synth root).
// Unlike the upstream player's _64klang_Render it leaves MXCSR alone: round-to-nearest, no flush-to-zero, which is what
// WebAssembly arithmetic does. Built for x86_64 with -msse4.1 (natively or under Rosetta 2) by test/test.sh.
// Usage: native-ref <out.raw> <seconds>   (writes interleaved float32 stereo, no header)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "Synth.h"
#include "SynthNode.h"
#include "SynthAllocator.h"
#define INCLUDE_NODES
#include "64k2Patch.h"
#include "64k2Song.h"

extern uint8_t* DeltaStream;
extern int FrameSize;
extern uint32_t StreamIndex[65536];
extern uint32_t TimeStamp[65536];
bool ProcessStream(uint32_t currentTimeStamp, uint32_t& streamIndex);

int main(int argc, char** argv)
{
	if (argc < 3) { fprintf(stderr, "usage: native-ref <out.raw> <seconds>\n"); return 2; }
#if defined(__x86_64__) || defined(__i386__)
	if (k64_getcsr() & 0xe040) fprintf(stderr, "native-ref: MXCSR is not at round-to-nearest without FTZ/DAZ\n");
#endif
	_64klang_Init(SynthStream, SynthNodes, SynthMonoConstantOffset, SynthStereoConstantOffset, SynthMaxOffset);
	// the setup _64klang_Render does before its loop
	SynthGlobalState.CurrentBPM = sample_t((double)(*((float*)SynthGlobalState.SongStream)));
	uint32_t len = *((uint32_t*)(SynthGlobalState.SongStream + 4));
	FrameSize = *((uint32_t*)(SynthGlobalState.SongStream + 8));
	memset(StreamIndex, 0, sizeof(StreamIndex));
	memset(TimeStamp, 0xff, sizeof(TimeStamp));
	uint32_t want = (uint32_t)(atof(argv[2]) * 44100);
	if (want < len) len = want;
	float* buf = (float*)calloc((size_t)(len + FrameSize) * 2, sizeof(float));
	float* dst = buf;
	for (uint32_t pos = 0; pos < len;)
	{
		DeltaStream = SynthGlobalState.SongStream + 16;
		uint32_t streamIndex = 0;
		while (ProcessStream(pos, streamIndex));
		for (int n = FrameSize; n--; pos++)
		{
			SynthNode* root = SynthGlobalState.GlobalNodes[0];
			root->tick(root);
			*dst++ = (float)root->out.d[0];
			*dst++ = (float)root->out.d[1];
			SynthGlobalState.CurrentTick++;
		}
		SynthDeferredFree();
	}
	FILE* f = fopen(argv[1], "wb");
	if (!f) return 1;
	fwrite(buf, sizeof(float), (size_t)len * 2, f);
	fclose(f);
	return 0;
}
