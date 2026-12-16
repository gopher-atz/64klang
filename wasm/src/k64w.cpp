// WebAssembly entry points for the 64klang3 player engine.
// Same loop as engine/Synth.cpp _64klang_Render, split into resumable chunks so a worker can report progress.
#ifndef USE_BLOBS
#include "64k2Patch.h"      // without INCLUDE_NODES: only the *_SKIP defines this song's engine build was cut to
#endif
#include "Synth.h"
#include "SynthNode.h"
#include "SynthAllocator.h"

extern uint8_t* DeltaStream;
extern int FrameSize;
extern uint32_t StreamIndex[65536];
extern uint32_t TimeStamp[65536];
bool ProcessStream(uint32_t currentTimeStamp, uint32_t& streamIndex);

static uint32_t s_pos, s_len;

#define EXPORT(name) extern "C" __attribute__((export_name(#name)))

EXPORT(k64w_alloc) void* k64w_alloc(int n) { return SynthMalloc(n); }

// patch = SynthNodes WORD array, song = SynthStream bytes (delta-decoded in place by _64klang_Init).
// USE_BLOBS build (full-feature engine): patch = the plugin's 64k2Patch.h.blob, which carries the offsets itself.
EXPORT(k64w_init) int k64w_init(void* patch, uint32_t const1, uint32_t const2, uint32_t maxOffset, uint8_t* song)
{
#ifdef USE_BLOBS
	(void)const1; (void)const2; (void)maxOffset;
	_64klang_Init(song, patch);
#else
	_64klang_Init(song, patch, const1, const2, maxOffset);
#endif
	SynthGlobalState.CurrentBPM = sample_t((double)(*((float*)SynthGlobalState.SongStream)));
	s_len = *((uint32_t*)(SynthGlobalState.SongStream + 4));
	FrameSize = *((uint32_t*)(SynthGlobalState.SongStream + 8));
	SynthMemSet(StreamIndex, sizeof(uint32_t) * 65536, 0);
	SynthMemSet(TimeStamp, sizeof(int) * 65536, 0xff);
	s_pos = 0;
	return (int)s_len;
}

EXPORT(k64w_frame_size) int k64w_frame_size() { return FrameSize; }
EXPORT(k64w_position) int k64w_position() { return (int)s_pos; }

// Render up to `frames` quantization frames (FrameSize samples each) as interleaved stereo float into dst.
// Returns the number of stereo samples written (0 when the song is done).
EXPORT(k64w_render) int k64w_render(float* dst, int frames)
{
	int written = 0;
	while (frames-- > 0 && s_pos < s_len)
	{
		DeltaStream = SynthGlobalState.SongStream + 16;
		uint32_t streamIndex = 0;
		while (ProcessStream(s_pos, streamIndex));
		int n = FrameSize;
		while (n--)
		{
			SynthNode* root = SynthGlobalState.GlobalNodes[0];
			root->tick(root);
			*dst++ = (float)root->out.d[0];
			*dst++ = (float)root->out.d[1];
			SynthGlobalState.CurrentTick++;
			s_pos++;
			written++;
		}
		SynthDeferredFree();
	}
	return written;
}
