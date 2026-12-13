// nyxlate in.gen11.krn out.gen12.krn [out.gen12.asm] : translate one kernel.
#include "ny_g11to12.hpp"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

int main(int argc, char **argv) {
	gNyFuseSafeLoops = getenv("NY_FUSE") != nullptr;
	if (argc < 3) {
		fprintf(stderr, "usage: nyxlate in.krn out.krn [out.asm]\n");
		return 2;
	}
	std::ifstream f(argv[1], std::ios::binary);
	std::vector<uint8_t> in((std::istreambuf_iterator<char>(f)), {});
	std::vector<uint8_t> out;
	std::string err, text;
	// NYX_PIXEL=1: apply fused-EU-safe pixel selections.
	// NYX_OFFSETS=0xa28,0xb28: Gen11 offsets to map (printed as gen11 -> gen12).
	std::vector<uint32_t> offsets, given;
	if (const char *o = getenv("NYX_OFFSETS"))
		for (char *end; *o; o = *end ? end + 1 : end)
			offsets.push_back(static_cast<uint32_t>(strtoul(o, &end, 0)));
	given = offsets;
	if (!nyTranslateGen11(in.data(), in.size(), out, err, &text, getenv("NYX_DROPDBG0") != nullptr, offsets.empty() ? nullptr : &offsets, getenv("NYX_PIXEL") != nullptr)) {
		fprintf(stderr, "%s: %s\n", argv[1], err.c_str());
		if (argc > 3)
			std::ofstream(argv[3]) << text;
		return 1;
	}
	std::ofstream(argv[2], std::ios::binary).write(reinterpret_cast<const char *>(out.data()), out.size());
	if (argc > 3)
		std::ofstream(argv[3]) << text;
	printf("%zu -> %zu bytes\n", in.size(), out.size());
	for (size_t i = 0; i < offsets.size(); i++)
		printf("  0x%x -> 0x%x\n", given[i], offsets[i]);
	return 0;
}
