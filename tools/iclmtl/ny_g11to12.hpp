#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Translate one Gen11 kernel (raw ISA, ending at its last EOT; trailing padding
// is ignored) into Gen12LP ISA. Returns false with a reason in err.
// dropDbg0 removes the compiler's "mov dbg0.0 0" (needed to fit some
// in-place translations). offsets: Gen11 instruction offsets (patch token skip
// offsets, symbol and relocation offsets) rewritten in place to the
// corresponding Gen12 offsets; an offset equal to inLen maps to the end.
// pixelShader converts proven uniform forward selections to SIMT branches for
// Gen12LP fused EU pairs. Offset-bearing compute kernels keep their existing path.
// Functions placed after the last EOT are kept when an offset points at them.
bool nyTranslateGen11(const void *in, size_t inLen, std::vector<uint8_t> &out, std::string &err,
                      std::string *gen12Text = nullptr, bool dropDbg0 = false, std::vector<uint32_t> *offsets = nullptr, bool pixelShader = false);
// Text-level rewrite only (IGA Gen11 syntax in, Gen12 syntax out); markBefore:
// instruction indices that get a no-op offset marker (0x4E47000n) in front.
// Instructions below keepInstructions survive the trim after the last EOT.
std::string nyTranslateText(const std::string &gen11, bool dropDbg0 = false, const std::vector<int> &markBefore = {},
                            int keepInstructions = 0, bool pixelShader = false);
// The kernel driver runs a Gen12 kernel only if it starts with this compacted
// instruction: (W) mov (8|M0) r127.0<1>:f r127.0<8;8,1>:f (a no-op).
constexpr uint8_t kNgMarker[8] = {0x61, 0x00, 0x7f, 0x64, 0x00, 0x7f, 0x10, 0x00};
// Kernels that call functions start with (W) mov (8|M0) r127.0<1>:ud
// r127.0<8;8,1>:ud instead. Gen12LP fuses EU thread pairs, and an indirect
// call takes one thread's target for both threads of a pair; Gen11 code has
// no fused-call workaround, so the kernel driver dispatches these unfused.
constexpr uint8_t kNgCallMarker[8] = {0x61, 0x00, 0x03, 0x80, 0x20, 0x02, 0x05, 0x7f}; // first 8 bytes (not compacted)
// OpenCL kernels only: rewrite uniform NoMask loop back edges inside SIMT
// blocks as while (fused EU pairs), see fuseSafeLoops.
extern bool gNyFuseSafeLoops;
inline bool nyIsMarker(const void *p) {
	const uint8_t *b = static_cast<const uint8_t *>(p);
	for (int i = 0; i < 8; i++)
		if (b[i] != kNgMarker[i])
			goto call;
	return true;
call:
	for (int i = 0; i < 8; i++)
		if (b[i] != kNgCallMarker[i])
			return false;
	return true;
}
