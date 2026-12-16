// Gen11 -> Gen12LP kernel ISA translation (C++ port of build/claude/icl-mig/cc/g11to12.py).
// Disassembles with IGA for Gen11, rewrites the text (send forms, removed
// instruction options, Gen12LP-missing math functions) and reassembles for
// Gen12p1 with automatic software scoreboard dependencies.
#include <unistd.h>
#include <cstdio>
#include <climits>
#include "ny_g11to12.hpp"
#include "iga.h"
#include <regex>
#include <set>
#include <bitset>
#include <map>
#include <sstream>
#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace {

const char *sfidName(unsigned v) {
	switch (v) {
	case 0x0: return "null";
	case 0x2: return "smpl";
	case 0x3: return "gtwy";
	case 0x4: return "dc2";
	case 0x5: return "rc";
	case 0x6: return "urb";
	case 0x7: return "ts";
	case 0x8: return "vme";
	case 0x9: return "dcro";
	case 0xA: return "dc0";
	case 0xB: return "pixi";
	case 0xC: return "dc1";
	case 0xD: return "cre";
	default: return nullptr;
	}
}

struct Fail {
	std::string why;
};

const std::regex &kSendRe() {
	static const std::regex r(R"(^(\s*(?:\([^)]*\)\s*)?)(sendsc|sends|sendc|send)\s+(\([^)]*\))\s+(.*?)\s*(\{[^}]*\})?\s*(?://.*)?$)");
	return r;
}
const std::regex &kRegRe() {
	static const std::regex r(R"(^(null|r\d+)(?::\w+)?$)");
	return r;
}
const std::regex &kMath2Re() {
	static const std::regex r(R"(^(\s*(?:\([^)]*\)\s*)?)math\.(pow|fdiv)\s+\((\d+)\|(M\d+)\)\s+(\S+)\s+(\S+)\s+(\S+)\s*(\{[^}]*\})?\s*$)");
	return r;
}
const std::regex &kImmMathRe() {
	static const std::regex r(R"(^(\s*(?:\([^)]*\)\s*)?)(math\.\w+)\s+(\([^)]*\))\s+(.*?)\s+(-?[0-9.e+-]+:(?:f|d|ud|w|uw))\s*(\{[^}]*\})?\s*$)");
	return r;
}

std::vector<std::string> split(const std::string &s) {
	std::istringstream in(s);
	std::vector<std::string> v;
	for (std::string t; in >> t;)
		v.push_back(t);
	return v;
}

std::string trimRight(std::string s) {
	while (!s.empty() && isspace(static_cast<unsigned char>(s.back())))
		s.pop_back();
	return s;
}

unsigned long parseNum(const std::string &s) {
	size_t used = 0;
	unsigned long v = 0;
	try {
		v = std::stoul(s, &used, 0);
	} catch (...) {
		throw Fail {"not a number: " + s};
	}
	if (used != s.size())
		throw Fail {"not a number: " + s};
	return v;
}

std::string regOf(const std::string &t) {
	std::smatch m;
	if (!std::regex_match(t, m, kRegRe()))
		throw Fail {"unexpected send operand " + t};
	return m[1];
}

std::string fixOpts(const std::string &opts) {
	if (opts.empty())
		return "";
	std::string body = opts.substr(1, opts.size() - 2), out;
	std::stringstream ss(body);
	for (std::string o; std::getline(ss, o, ',');) {
		o.erase(0, o.find_first_not_of(" \t"));
		o = trimRight(o);
		if (o.empty() || o == "Switch" || o == "Compacted" || o == "NoPreempt")
			continue;
		out += (out.empty() ? "" : ",") + o;
	}
	return out.empty() ? "" : " {" + out + "}";
}

struct Ctx;
long a0Value(Ctx &ctx, int sub);

std::string convSend(const std::smatch &m, Ctx &ctx) {
	const std::string op = m[2];
	auto toks = split(m[4]);
	std::string dst, src0, src1 = "null", exd, desc;
	if (op == "send" || op == "sendc") {
		if (toks.size() != 4)
			throw Fail {"send operand count"};
		dst = toks[0], src0 = toks[1], exd = toks[2], desc = toks[3];
	} else {
		if (toks.size() != 5)
			throw Fail {"sends operand count"};
		dst = toks[0], src0 = toks[1], src1 = toks[2], exd = toks[3], desc = toks[4];
	}
	static const std::regex a0Reg(R"(^a0\.(\d+)(?::\w+)?$)");
	std::smatch am;
	char buf[32];
	unsigned long ex;
	if (std::regex_match(exd, am, a0Reg)) {
		// Indirect extended descriptor: Gen12 takes the SFID from the
		// instruction, so it must be known from the a0 write before the send.
		const long v = a0Value(ctx, std::stoi(am[1]));
		if (v < 0)
			throw Fail {"indirect send with unknown " + exd};
		ex = static_cast<unsigned long>(v);
		snprintf(buf, sizeof(buf), "a0.%s", am[1].str().c_str());
	} else {
		ex = parseNum(exd);
		snprintf(buf, sizeof(buf), "0x%lX", ex & ~0x2FUL); // [3:0] SFID, [5] legacy EOT
	}
	if (!std::regex_match(desc, a0Reg))
		parseNum(desc);
	const char *sfid = sfidName(ex & 0xF);
	if (!sfid)
		throw Fail {"unknown SFID"};
	const std::string base = (op == "sendc" || op == "sendsc") ? "sendc" : "send";
	return std::string(m[1]) + base + "." + sfid + " " + std::string(m[3]) + " " + regOf(dst) + " " + regOf(src0) + " " +
	       regOf(src1) + " " + buf + " " + desc + fixOpts(m[5]);
}

std::string stripComment(const std::string &l) {
	auto p = l.find("//");
	return p == std::string::npos ? l : l.substr(0, p);
}

int typeSize(const std::string &t) {
	if (t == "b" || t == "ub")
		return 1;
	if (t == "w" || t == "uw" || t == "hf")
		return 2;
	if (t == "q" || t == "uq" || t == "df")
		return 8;
	return 4;
}

// Registers [first, last] an operand touches, from its region and the exec
// size. Unparsable regions fall back to four registers.
struct Span {
	int first = -1, last = -1;
	bool full = false; // whole registers written (for destinations)
};

Span operandSpan(const std::string &op, int exec, bool dst) {
	static const std::regex re(R"(^(?:\([^)]*\))?-?(?:\([^)]*\))?r(\d+)(?:\.(\d+))?(?:<([\d;,]+)>)?(?::(\w+))?$)");
	std::smatch m;
	Span s;
	if (!std::regex_match(op, m, re))
		return s;
	const int r = std::stoi(m[1]), sub = m[2].matched ? std::stoi(m[2]) : 0;
	const int ts = m[4].matched ? typeSize(m[4]) : 4;
	std::vector<int> rg;
	if (m[3].matched) {
		std::stringstream ss(m[3]);
		for (std::string t; std::getline(ss, t, (m[3].str().find(';') != std::string::npos && rg.empty()) ? ';' : ',');)
			rg.push_back(std::stoi(t));
	}
	long bytes;
	if (dst) {
		const int hs = rg.empty() ? 1 : rg[0];
		bytes = static_cast<long>(sub) * ts + static_cast<long>(exec - 1) * hs * ts + ts;
		s.full = sub == 0 && hs == 1 && (static_cast<long>(exec) * ts) % 32 == 0;
	} else if (rg.size() == 3) { // <V;W,H>
		const int v = rg[0], w = std::max(rg[1], 1), h = rg[2];
		bytes = static_cast<long>(sub) * ts + static_cast<long>(exec / w - 1) * v * ts + static_cast<long>(w - 1) * h * ts + ts;
		if (exec < w)
			bytes = static_cast<long>(sub) * ts + static_cast<long>(exec - 1) * h * ts + ts;
	} else if (rg.size() == 2) { // ternary <V;H>
		bytes = static_cast<long>(sub) * ts + static_cast<long>(exec - 1) * std::max(rg[0], rg[1]) * ts + ts;
	} else if (rg.size() == 1) { // ternary <H>
		bytes = static_cast<long>(sub) * ts + static_cast<long>(exec - 1) * rg[0] * ts + ts;
	} else {
		bytes = 4L * 32;
	}
	s.first = r;
	s.last = r + static_cast<int>(std::max(bytes - 1, 0L) / 32);
	return s;
}

// GRF live intervals in instruction order: [lo, hi] per register. A register
// whose first touch is not an unpredicated full write is live from entry.
// Intervals crossing a backward branch are stretched over the whole loop.
struct Liveness {
	int lo[128], hi[128];
	// Per line: registers read (or partially written) and fully written;
	// stop marks labels, control flow, EOT and unparsed lines.
	std::vector<std::bitset<128>> reads, kills;
	std::vector<bool> stop;
	Liveness(const std::vector<std::string> &lines) : reads(lines.size()), kills(lines.size()), stop(lines.size(), false) {
		std::fill(lo, lo + 128, -1);
		std::fill(hi, hi + 128, -1);
		static const std::regex flow(R"(^\s*(?:\([^)]*\)\s*)?(?:jmpi|goto|join|if|else|endif|while|break|cont|halt|call|calla|ret|brc|brd)\b.*)");
		static const std::regex labelLine(R"(^\s*L\d+:.*)");
		static const std::regex instr(R"(^\s*(\([^)]*\)\s*)?([a-z][\w.]*)\s+\((\d+)\|M\d+\)\s*(?:\([a-z]+\)f\d\.\d\s+)?(.*?)\s*(\{[^}]*\})?\s*$)");
		static const std::regex labelDef(R"(^\s*(L\d+):\s*$)");
		static const std::regex labelUse(R"(\b(L\d+)\b)");
		std::map<std::string, int> labels;
		for (size_t i = 0; i < lines.size(); i++) {
			std::smatch m;
			if (std::regex_match(lines[i], m, labelDef))
				labels[m[1]] = static_cast<int>(i);
		}
		auto touch = [&](int r0, int r1, int i, bool kill) {
			for (int r = std::max(r0, 0); r <= r1 && r < 128; r++) {
				if (lo[r] < 0)
					lo[r] = kill ? i : 0;
				hi[r] = i;
				if (i < static_cast<int>(reads.size()))
					(kill && !reads[i][r] ? kills[i] : reads[i]).set(r);
			}
		};
		std::vector<std::pair<int, int>> loops;
		for (size_t idx = 0; idx < lines.size(); idx++) {
			const int i = static_cast<int>(idx);
			const std::string l = stripComment(lines[idx]);
			std::smatch m;
			if (std::regex_match(l, flow) || std::regex_match(l, labelLine) || lines[idx].find("EOT") != std::string::npos)
				stop[idx] = true;
			if (std::regex_match(l, m, kSendRe())) {
				auto toks = split(m[4]);
				if (toks.size() < 4)
					continue;
				const int exec = std::stoi(m[3].str().substr(1));
				unsigned long desc = 0, exd = 0;
				bool known = true;
				try {
					desc = parseNum(toks[toks.size() - 1]);
					exd = parseNum(toks[toks.size() - 2]);
				} catch (const Fail &) {
					known = false;
				}
				const int rlen = known ? (desc >> 20) & 0x1F : 16, mlen = known ? (desc >> 25) & 0xF : 16, xlen = known ? (exd >> 6) & 0xF : 16;
				std::vector<std::string> regs(toks.begin(), toks.end() - 2);
				std::vector<int> spans {rlen, mlen};
				if (regs.size() == 3)
					spans.push_back(xlen);
				const bool pred = m[1].str().find('f') != std::string::npos;
				// Sources first: a register read and written by one send stays live-in.
				for (size_t k = 1; k < regs.size() && k < spans.size(); k++) {
					std::smatch rm;
					if (std::regex_match(regs[k], rm, kRegRe()) && rm[1].str()[0] == 'r') {
						const int r = std::stoi(rm[1].str().substr(1));
						touch(r, r + std::max(spans[k], 1) - 1, i, false);
					}
				}
				std::smatch rm;
				if (!regs.empty() && std::regex_match(regs[0], rm, kRegRe()) && rm[1].str()[0] == 'r') {
					const int r = std::stoi(rm[1].str().substr(1));
					touch(r, r + std::max(spans[0], 1) - 1, i, !pred && exec >= 8);
				}
				continue;
			}
			std::smatch lm;
			for (std::sregex_iterator it(l.begin(), l.end(), labelUse), end; it != end; ++it) {
				auto t = labels.find((*it)[1]);
				if (t != labels.end() && t->second < i && !std::regex_match(l, lm, labelDef))
					loops.push_back({t->second, i});
			}
			if (!std::regex_match(l, m, instr)) {
				stop[idx] = true;
				// Unknown form: every rN it names is live across the whole kernel.
				static const std::regex grf(R"(\br(\d+)\b)");
				for (std::sregex_iterator it(l.begin(), l.end(), grf), end; it != end; ++it) {
					const int r = std::stoi((*it)[1]);
					touch(r, r + 3, 0, false);
					touch(r, r + 3, static_cast<int>(lines.size()), false);
				}
				continue;
			}
			const int exec = std::stoi(m[3]);
			// (W) alone is NoMask, not a predicate: it writes every channel.
			const bool pred = m[1].matched && m[1].str().find('f') != std::string::npos;
			auto ops = split(m[4]);
			// Branch/label operands and non-GRF operands produce empty spans.
			for (size_t k = 1; k < ops.size(); k++) {
				Span sp = operandSpan(ops[k], exec, false);
				if (sp.first < 0 && ops[k].find('r') != std::string::npos && std::regex_search(ops[k], std::regex(R"(^(?:\([^)]*\))?-?(?:\([^)]*\))?r\d)")))
					sp.first = std::stoi(ops[k].substr(ops[k].find('r') + 1)), sp.last = sp.first + 3;
				if (sp.first >= 0)
					touch(sp.first, sp.last, i, false);
			}
			if (!ops.empty()) {
				Span sp = operandSpan(ops[0], exec, true);
				if (sp.first >= 0) {
					const bool kill = sp.full && !pred && m[2].str().rfind("sel", 0) != 0;
					if (kill)
						touch(sp.first, sp.last, i, true);
					else
						touch(sp.first, sp.last, i, false);
				} else if (ops[0].find('r') != std::string::npos && std::regex_search(ops[0], std::regex(R"(^(?:\([^)]*\))?r\d)"))) {
					const int r = std::stoi(ops[0].substr(ops[0].find('r') + 1));
					touch(r, r + 3, i, false);
				}
			}
		}
		for (bool changed = true; changed;) {
			changed = false;
			for (auto &lp : loops)
				for (int r = 0; r < 128; r++)
					if (lo[r] >= 0 && lo[r] <= lp.second && hi[r] >= lp.first && (lo[r] > lp.first || hi[r] < lp.second)) {
						lo[r] = std::min(lo[r], lp.first);
						hi[r] = std::max(hi[r], lp.second);
						changed = true;
					}
		}
	}
	bool liveAt(int r, int i) const {
		if (!(lo[r] >= 0 && lo[r] <= i && i <= hi[r]))
			return false;
		// Dead anyway if, straight after line i in the same block, the next
		// access is a full write: every path from i passes that write first.
		if (i < 0 || i >= static_cast<int>(reads.size()) || reads[i][r] || kills[i][r])
			return true;
		for (size_t j = i + 1; j < reads.size() && !stop[j]; j++) {
			if (reads[j][r])
				return true;
			if (kills[j][r])
				return false;
		}
		return true;
	}
};

struct Ctx {
	Liveness live;
	int cur = 0;
	std::set<int> taken; // temps handed out for the current line
	long a0[16] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1}; // last immediate per a0 subregister
	explicit Ctx(const std::vector<std::string> &lines) : live(lines) {}
	void line(int i) {
		cur = i;
		taken.clear();
	}
	bool usable(int r) const { return !live.liveAt(r, cur) && !taken.count(r); }
	int tmp(int n = 1) {
		for (int r = 1; r + n - 1 < 127; r++) {
			bool ok = true;
			for (int k = 0; k < n && ok; k++)
				ok = usable(r + k);
			if (ok) {
				for (int k = 0; k < n; k++)
					taken.insert(r + k);
				return r;
			}
		}
		throw Fail {"no free GRF at line " + std::to_string(cur)};
	}
};

long a0Value(Ctx &ctx, int sub) {
	return sub >= 0 && sub < 16 ? ctx.a0[sub] : -1;
}

int baseReg(const std::string &op) {
	static const std::regex r(R"(\br(\d+)\.)");
	std::smatch m;
	return std::regex_search(op, m, r) ? std::stoi(m[1]) : -1;
}

bool overlap(const std::string &a, const std::string &b, int n) {
	int ra = baseReg(a), rb = baseReg(b);
	return ra >= 0 && rb >= 0 && std::abs(ra - rb) < n;
}

// Gen12LP has no math.pow / math.fdiv: pow = exp2(y*log2 x), fdiv = a*inv(b).
std::string lowerMath2(const std::smatch &m, Ctx &ctx) {
	const int w = std::stoi(m[3]);
	const std::string ex = "(" + m[3].str() + "|" + m[4].str() + ")", pre = m[1];
	const int n = std::max(1, w * 4 / 32);
	const std::string o = m[8].matched && m[8].length() ? " " + m[8].str() : "";
	const std::string dst = m[5], s0 = m[6], s1 = m[7], fn = m[2];
	// A (sat) destination modifier belongs to the final result only: on the
	// intermediate it clamps inv(b) (or log2 x) to [0, 1], so a/b with b < 1
	// came out as a (RenderBox's antialiasing coverage d/w).
	const std::string bare = dst.compare(0, 5, "(sat)") == 0 ? dst.substr(5) : dst;
	const std::string keep = fn == "pow" ? s1 : s0;
	std::string treg, tsrc;
	const auto colon = dst.rfind(':');
	const std::string ty = colon == std::string::npos ? "f" : dst.substr(colon + 1);
	if (overlap(bare, keep, n)) {
		int t = ctx.tmp(n);
		treg = "r" + std::to_string(t) + ".0<1>:" + ty;
		tsrc = "r" + std::to_string(t) + ".0<8;8,1>:" + ty;
	} else {
		static const std::regex sub(R"(\.(\d+)<)");
		std::smatch sm;
		if (!std::regex_search(bare, sm, sub) || baseReg(bare) < 0)
			throw Fail {"math dst form " + dst};
		treg = bare;
		tsrc = "r" + std::to_string(baseReg(bare)) + "." + sm[1].str() + "<8;8,1>:" + ty;
	}
	if (fn == "pow")
		return pre + "math.log " + ex + " " + treg + " " + s0 + o + "\n" + pre + "mul " + ex + " " + treg + " " + tsrc + " " + s1 + o +
		       "\n" + pre + "math.exp " + ex + " " + dst + " " + tsrc + o;
	return pre + "math.inv " + ex + " " + treg + " " + s1 + o + "\n" + pre + "mul " + ex + " " + dst + " " + s0 + " " + tsrc + o;
}

std::string convert(const std::string &line, Ctx &ctx) {
	static const std::regex label(R"(^\s*(L\d+:|$))");
	static const std::regex waitN0(R"(^\s*\(W\)\s+wait\s+n0\.0.*)");
	static const std::regex trailOpts(R"(^(.*?)(\{[^}]*\})\s*$)");
	static const std::regex isMath2(R"(^\s*(?:\([^)]*\)\s*)?math\.(pow|fdiv)\s.*)");
	static const std::regex numLead(R"(^-?[0-9.].*)");
	std::string s = trimRight(line);
	if (std::regex_match(s, label))
		return s;
	std::smatch m;
	static const std::regex a0Write(R"(^\s*(?:\(W\)\s*)?mov\s+\(1\|M0\)\s+a0\.(\d+)<1>:ud\s+(0x[0-9A-Fa-f]+):u?[dw]\b.*)");
	// Bindless sampler/surface: a0 = surface state offset (64-byte aligned,
	// so its low bits are zero) + immediate SFID/length bits.
	static const std::regex a0Add(
	    R"(^\s*(?:\(W\)\s*)?add\s+\(1\|M0\)\s+a0\.(\d+)<1>:ud\s+r\d+\.\d+<0;1,0>:ud\s+(0x[0-9A-Fa-f]+):ud\b.*)");
	static const std::regex a0Any(R"(^\s*(?:\([^)]*\)\s*)?\w+(?:\.\w+)?\s+\([^)]*\)\s+a0\.(\d+).*)");
	if ((std::regex_match(s, m, a0Write) || std::regex_match(s, m, a0Add)) && std::stoi(m[1]) < 16)
		ctx.a0[std::stoi(m[1])] = static_cast<long>(std::stoul(m[2], nullptr, 16));
	else if (std::regex_match(s, m, a0Any) && std::stoi(m[1]) < 16)
		ctx.a0[std::stoi(m[1])] = -1; // written some other way
	if (std::regex_match(s, m, kSendRe()))
		return convSend(m, ctx);
	s = trimRight(stripComment(s));
	if (std::regex_match(s, waitN0))
		return "(W)     sync.bar                             null";
	if (std::regex_match(s, m, trailOpts))
		s = trimRight(m[1]) + fixOpts(m[2]);
	static const std::regex smov(R"(^\s*(\(W\)\s*)?smov\s+(\((8|16)\|M(0|8|16|24)\))\s+(r\[a0\.\d+(?:,\s*-?\d+)?\]<1>:\w+)\s+(\S+)\s+(0x[0-9A-Fa-f]+|\d+):uw$)");
	if (std::regex_match(s, m, smov)) {
		const unsigned width = std::stoul(m[3]);
		const unsigned channel = std::stoul(m[4]);
		const unsigned mask = parseNum(m[7]);
		// smov fuses "mov (1) flag imm" + "(flag) mov" (IGC Optimizer::createSmov):
		// the immediate is the flag value itself, channel c enabled by bit c % 16
		// (an M8 half uses bits 15:8), not a mask relative to the start channel.
		if (channel % width || mask > 0xFFFF)
			throw Fail {"unsupported smov channel mask: " + s};
		const std::string flag = channel < 16 ? "f0.0" : "f0.1";
		const std::string saved = "r" + std::to_string(ctx.tmp());
		const std::string predicate = m[1].matched ? "(W&" : "(";
		return "(W) mov (1|M0) " + saved + ".0<1>:uw " + flag + "<0;1,0>:uw\n" +
		       "(W) mov (1|M0) " + flag + "<1>:uw " + std::to_string(mask) + ":uw\n" +
		       predicate + "f0.0) mov " + m[2].str() + " " + m[5].str() + " " + m[6].str() + "\n" +
		       "(W) mov (1|M0) " + flag + "<1>:uw " + saved + ".0<0;1,0>:uw";
	}
	// Ternary src regions: Gen12 has no vertical stride 2. <2;1> (width 2,
	// row pitch 2) is contiguous, the same elements as <4;1>.
	for (size_t p; (p = s.find("<2;1>")) != std::string::npos;)
		s.replace(p, 5, "<4;1>");
	if (std::regex_match(s, isMath2)) {
		std::smatch mm;
		if (!std::regex_match(s, mm, kMath2Re()))
			throw Fail {"math form: " + s};
		if (mm[2] == "fdiv" && std::regex_match(mm[7].str(), numLead)) {
			const int t = ctx.tmp();
			const std::string imm = mm[7], ty = imm.substr(imm.find(':') + 1);
			const std::string treg = "r" + std::to_string(t);
			std::string r = s;
			r.replace(r.rfind(imm), imm.size(), treg + ".0<0;1,0>:" + ty);
			std::smatch m2;
			std::regex_match(r, m2, kMath2Re());
			return "(W)     mov (1|M0)               " + treg + ".0<1>:" + ty + "    " + imm + "\n" + lowerMath2(m2, ctx);
		}
		return lowerMath2(mm, ctx);
	}
	if (std::regex_match(s, m, kImmMathRe())) {
		const int t = ctx.tmp();
		const std::string imm = m[5], ty = imm.substr(imm.find(':') + 1), treg = "r" + std::to_string(t);
		return "(W)     mov (1|M0)               " + treg + ".0<1>:" + ty + "    " + imm + "\n" + m[1].str() + m[2].str() + " " + m[3].str() +
		       " " + m[4].str() + " " + treg + ".0<0;1,0>:" + ty + (m[6].length() ? " " + m[6].str() : "");
	}
	return s;
}

std::string diagText(iga_context_t ctx) {
	const iga_diagnostic_t *ds = nullptr;
	uint32_t n = 0;
	std::string out;
	if (iga_context_get_errors(ctx, &ds, &n) == IGA_SUCCESS)
		for (uint32_t i = 0; i < n; i++)
			out += std::string(ds[i].message ? ds[i].message : "?") + "; ";
	return out;
}

} // namespace

// Gen11 function calls and returns (IGC's SKL "jmpi" form, fixed distances
// for uncompacted 16-byte instructions, post-increment jmpi):
//   call: add rX=-ip+rT; add rX+=-64; add rR=ip+0x20; jmpi rX
//   ret:  add rX=-ip+rX; add rX+=-48; jmpi rX
// Gen12's jmpi is pre-increment and IGA lays the code out anew, so the
// constants become sentinels (kNgJumpSentinel/kNgReturnSentinel | n) that
// nyTranslateGen11 replaces with the assembled distances.
constexpr uint32_t kNgJumpSentinel = 0x4E4C0000, kNgReturnSentinel = 0x4E4D0000;

struct JumpGroup {
	size_t lines = 0;
	std::string text;
};

JumpGroup jumpGroup(const std::vector<std::string> &lines, size_t i, unsigned n) {
	static const std::regex negIp(R"(^\s*\(W\)\s+add\s+\(1\|M0\)\s+(r\d+)\.0<1>:ud\s+-ip<0;1,0>:ud\s+(r\d+)\.0<0;1,0>:ud\s*$)");
	static const std::regex adjust(R"(^\s*\(W\)\s+add\s+\(1\|M0\)\s+(r\d+)\.0<1>:ud\s+(r\d+)\.0<0;1,0>:ud\s+(-\d+):d\s*$)");
	static const std::regex retIp(R"(^\s*\(W\)\s+add\s+\(1\|M0\)\s+(r\d+)\.0<1>:ud\s+ip<0;1,0>:ud\s+0x20:ud\s*$)");
	static const std::regex jmpi(R"(^\s*\(W\)\s+jmpi\s+(r\d+)\.0\s*$)");
	auto line = [&](size_t k) { return k < lines.size() ? trimRight(stripComment(lines[k])) : std::string(); };
	std::smatch a, b, c, d;
	const std::string l0 = line(i), l1 = line(i + 1), l2 = line(i + 2), l3 = line(i + 3);
	if (!std::regex_match(l0, a, negIp) || !std::regex_match(l1, b, adjust) || b[1] != a[1] || b[2] != a[1])
		return {};
	char sentinel[16];
	snprintf(sentinel, sizeof(sentinel), "0x%08X", kNgJumpSentinel | n);
	const std::string x = a[1], first = "(W)     add (1|M0)               " + x + ".0<1>:ud    -ip<0;1,0>:ud     " + a[2].str() +
	                                    ".0<0;1,0>:ud {NoCompact}\n(W)     add (1|M0)               " + x + ".0<1>:ud    " + x +
	                                    ".0<0;1,0>:ud    " + sentinel + ":d {NoCompact}\n";
	if (b[3] == "-64" && std::regex_match(l2, c, retIp) && std::regex_match(l3, d, jmpi) && d[1] == x && c[1] != x) {
		snprintf(sentinel, sizeof(sentinel), "0x%08X", kNgReturnSentinel | n);
		return {4, first + "(W)     add (1|M0)               " + c[1].str() + ".0<1>:ud    ip<0;1,0>:ud      " + sentinel +
		               ":ud {NoCompact}\n(W)     jmpi                                 " + x + ".0 {NoCompact}"};
	}
	if (b[3] == "-48" && a[2] == x && std::regex_match(l2, d, jmpi) && d[1] == x)
		return {3, first + "(W)     jmpi                                 " + x + ".0 {NoCompact}"};
	return {};
}

// Gen12LP runs EU thread pairs fused. Gen11 code (no fusion) closes uniform
// loops inside SIMT if-blocks with a backward NoMask "(W&f) jmpi"; IGC never
// emits that for fused parts and uses SIMT "while" instead. A pair whose
// threads disagree on such a jmpi (one of them with all channels disabled in
// the block) never finishes: Geekbench 7's depthwise_convolution_2d hung the
// walker every inference. Turn those back edges into "(f) while" over the
// enclosing if's width, when the (W) cmp right before writes the flag for
// every channel of that width (so each channel sees the uniform decision).
bool gNyFuseSafeLoops = false;

static std::string fuseSafeLoops(const std::string &text) {
	std::vector<std::string> l;
	for (size_t at = 0, nl; at < text.size(); at = nl + 1) {
		nl = text.find('\n', at);
		if (nl == std::string::npos)
			nl = text.size();
		l.push_back(text.substr(at, nl - at));
	}
	static const std::regex label(R"(^\s*(L\d+):\s*$)");
	static const std::regex ifLine(R"(^\s*(\([^)]*\)\s*)?if\s+\((\d+)\|M0\).*)");
	static const std::regex endifLine(R"(^\s*endif\s.*)");
	static const std::regex backJmpi(R"(^\s*\(W&(~?f\d\.\d)\)\s+jmpi\s+(L\d+)\s*(\{[^}]*\})?\s*$)");
	// Both sources scalar (<0;1,0> region or immediate): every channel gets
	// channel 0's decision, the one the NoMask jmpi took.
	static const std::regex cmpFlag(
		R"(^\s*\(W\)\s+cmp\s+\((\d+)\|M(\d+)\)\s+\(\w+\)(f\d\.\d)\s+null\S*\s+(\S+)\s+(\S+)\s*(\{[^}]*\})?\s*$)");
	// A conditional modifier "(lt)f0.0" or a flag destination.
	static const std::regex flagWrite(R"((\)\s*\([a-z]+\)f\d\.\d|\)\s+f\d\.\d<|^\s*(\([^)]*\)\s*)?\w+(\.\w+)?\s+\(\d+\|M\d+\)\s+f\d\.\d))");
	static const std::regex controlFlow(R"(\b(jmpi|if|else|endif|while|brc|brd|call|calla|ret|goto|join|halt)\b)");
	auto scalar = [](const std::string &src) {
		return src.find("<0;1,0>") != std::string::npos || std::regex_match(src, std::regex(R"(^-?(0x[0-9A-Fa-f]+|\d+(\.\d+)?)(:\w+)?$)"));
	};
	std::map<std::string, size_t> labels;
	for (size_t i = 0; i < l.size(); i++) {
		std::smatch m;
		if (std::regex_match(l[i], m, label))
			labels[m[1]] = i;
	}
	std::vector<unsigned> widths;
	std::smatch m;
	for (size_t i = 0; i < l.size(); i++) {
		if (std::regex_match(l[i], m, ifLine)) {
			widths.push_back(std::stoul(m[2]));
			continue;
		}
		if (std::regex_match(l[i], endifLine)) {
			if (!widths.empty())
				widths.pop_back();
			continue;
		}
		if (widths.empty() || !std::regex_match(l[i], m, backJmpi))
			continue;
		const std::string pred = m[1], target = m[2];
		const auto t = labels.find(target);
		if (t == labels.end() || t->second >= i)
			continue;
		const unsigned width = widths.back();
		const std::string flag = pred[0] == '~' ? pred.substr(1) : pred;
		// Channels [0, width) of the flag written by the last (W) cmps of the
		// loop body (straight-line back to the loop label); any other write of
		// the flag, label or control flow in between ends the search.
		uint64_t covered = 0;
		for (size_t k = i; k-- > t->second + 1;) {
			std::smatch c;
			if (std::regex_match(l[k], c, cmpFlag) && c[3] == flag) {
				if (!scalar(c[4]) || !scalar(c[5]))
					break;
				const unsigned n = std::stoul(c[1]), q = std::stoul(c[2]);
				for (unsigned b = q; b < q + n && b < 64; b++)
					covered |= 1ULL << b;
				continue;
			}
			if (std::regex_search(l[k], flagWrite) && l[k].find(flag) != std::string::npos)
				break;
			if (std::regex_match(l[k], label) || std::regex_search(l[k], controlFlow))
				break;
		}
		const uint64_t need = width >= 64 ? ~0ULL : (1ULL << width) - 1;
		if ((covered & need) != need) {
			static const bool debug = getenv("NY_FUSE_DEBUG") != nullptr;
			if (debug)
				fprintf(stderr, "fuse: kept %s (if width %u, covered %llx)\n", l[i].c_str(), width,
				        static_cast<unsigned long long>(covered));
			continue;
		}
		l[i] = "(" + pred + ")  while (" + std::to_string(width) + "|M0)                        " + target;
	}
	std::string out;
	for (auto &s : l)
		out += s + "\n";
	if (!text.empty() && text.back() != '\n')
		out.pop_back();
	return out;
}

// Scalar NoMask jumps are uniform within one Gen11 thread, but not across a
// Gen12LP fused EU pair: adjacent primitives can have different flat inputs.
// Use SIMT reconvergence for proven single-entry, straight-line selections.
// Leave loops, calls, nested control flow and ambiguous flag definitions alone.
static std::string fuseSafePixelBranches(const std::string &text) {
	if (text.find("NYPIX") != std::string::npos)
		return text;
	std::vector<std::string> lines;
	std::istringstream input(text);
	for (std::string line; std::getline(input, line);)
		lines.push_back(line);
	std::vector<std::string> code = lines;
	for (auto &line : code)
		line = trimRight(stripComment(line));
	static const std::regex label(R"(^\s*(L\d+):\s*$)");
	static const std::regex jump(R"(^\s*\(W&(~?f\d\.\d)\)\s+jmpi\s+(L\d+)\s*$)");
	static const std::regex otherwise(R"(^\s*\(W\)\s+jmpi\s+(L\d+)\s*$)");
	static const std::regex compare(R"(^\s*\(W\)\s+cmp\s+\((8|16)\|M0\)\s+\(\w+\)(f\d\.\d)\s+null\S*\s+(\S+)\s+(\S+)\s*$)");
	static const std::regex flagWrite(R"((\)\s*\([a-z]+\)f\d\.\d|\)\s+f\d\.\d<|\s+f\d\.\d<))");
	static const std::regex flow(R"(\b(jmpi|if|else|endif|while|brc|brd|call|calla|ret|goto|join|halt)\b)");
	static const std::regex reference(R"(\bL\d+\b)");
	static const std::regex immediate(R"(^-?(0x[0-9a-fA-F]+|\d+(\.\d+)?)(:\w+)?$)");
	auto scalar = [&](const std::string &s) {
		return s.find("<0;1,0>") != std::string::npos || std::regex_match(s, immediate);
	};
	std::map<std::string, size_t> labels;
	std::map<std::string, std::vector<size_t>> refs;
	for (size_t i = 0; i < lines.size(); i++) {
		std::smatch m;
		if (std::regex_match(code[i], m, label)) {
			labels[m[1]] = i;
			continue;
		}
		for (std::sregex_iterator it(code[i].begin(), code[i].end(), reference), end; it != end; ++it)
			refs[it->str()].push_back(i);
	}
	static const std::regex execution(R"(\((\d+)\|M(\d+)\))");
	static const std::regex simtIf(R"(^\s*(\([^)]*\)\s*)?if\s+\()");
	static const std::regex simtEnd(R"(^\s*endif\s+\()");
	static const std::regex noMask(R"(^\s*\(W\)\s*)");
	static const std::regex noMaskPred(R"(^\s*\(W&([^)]*)\))");
	std::vector<unsigned> depth(lines.size());
	unsigned level = 0;
	for (size_t i = 0; i < code.size(); i++) {
		depth[i] = level;
		if (std::regex_search(code[i], simtIf))
			++level;
		else if (std::regex_search(code[i], simtEnd) && level)
			--level;
	}
	std::map<size_t, std::string> replace, after;
	for (size_t i = 0; i < lines.size(); i++) {
		std::smatch j;
		if (depth[i] || !std::regex_match(code[i], j, jump))
			continue;
		const std::string pred = j[1], target = j[2];
		const auto t = labels.find(target);
		if (t == labels.end() || t->second <= i)
			continue;
		// The last flag writer must broadcast a scalar comparison to every
		// channel of the selected width. A label is also a possible entry.
		unsigned width = 0;
		for (size_t k = i; k-- > 0;) {
			std::smatch c;
			if (std::regex_match(code[k], c, compare)) {
				const std::string flag = pred[0] == '~' ? pred.substr(1) : pred;
				if (c[2] == flag && scalar(c[3]) && scalar(c[4]))
					width = std::stoul(c[1]);
				break;
			}
			if (std::regex_match(code[k], label) || std::regex_search(code[k], flow) || std::regex_search(code[k], flagWrite))
				break;
		}
		if (!width)
			continue;
		size_t end = t->second, tail = t->second;
		while (tail > i + 1 && (code[tail - 1].empty() || std::regex_match(code[tail - 1], label)))
			--tail;
		std::smatch e;
		const bool hasElse = tail > i + 1 && std::regex_match(code[tail - 1], e, otherwise);
		if (hasElse) {
			const auto entry = labels.find(e[1]);
			if (entry == labels.end() || entry->second <= t->second)
				continue;
			end = entry->second;
		}
		bool safe = true;
		for (size_t k = i + 1; k <= end && safe; k++) {
			std::smatch ex;
			if (k < end && std::regex_search(code[k], ex, execution) && std::stoul(ex[1]) + std::stoul(ex[2]) > width)
				safe = false;
			if (k < end && code[k].find("EOT") != std::string::npos)
				safe = false;
			if (k < end && std::regex_search(code[k], flow) && !(hasElse && k == tail - 1))
				safe = false;
			std::smatch l;
			if (std::regex_match(code[k], l, label))
				for (size_t from : refs[l[1]])
					if (from != i && !(hasElse && from == tail - 1))
						safe = false;
		}
		if (!safe)
			continue;
		const std::string w = " (" + std::to_string(width) + "|M0) ";
		const std::string done = "NYPIX" + std::to_string(i), endif = "NYPIXEND" + std::to_string(i);
		const std::string inverse = pred[0] == '~' ? pred.substr(1) : "~" + pred;
		// IF's JIP is the first instruction of the else body, after ELSE.
		replace[i] = "(" + inverse + ") if" + w + (hasElse ? target : endif) + " " + endif;
		// SIMT keeps a masked-off fused partner at the same IP. Its old
		// NoMask instructions must now respect the selection's execution mask.
		for (size_t k = i + 1; k < end; k++)
			replace[k] = std::regex_replace(std::regex_replace(lines[k], noMask, "        "), noMaskPred, "($1)");
		if (hasElse)
			replace[tail - 1] = "else" + w + endif + " " + endif;
		after[end] = endif + ":\nendif" + w + done + "\n" + done + ":";
		i = end;
	}
	if (replace.empty())
		return text;
	std::string out;
	for (size_t i = 0; i < lines.size(); i++) {
		out += (replace.count(i) ? replace[i] : lines[i]) + "\n";
		if (after.count(i))
			out += after[i] + "\n";
	}
	return out;
}


// Gen12LP (TGL/RPL: Wa_1808850743) fuses EU thread pairs: both threads share
// one IP, so a scalar "jmpi" whose condition differs between the pair sends
// one of them down the other's path (IGC never emits jmpi on these parts,
// visa/FlowGraph.cpp convertJmpiToGoto). Turn every jmpi into SIMT control
// flow with a thread-uniform predicate: forward jumps become goto + join at
// the target, backward ones while. The jmpi condition is flag bit 0, so it is
// broadcast to every channel of the dispatch width first.
// A further hardware bug lets the "off" EU run NoMask instructions inside
// nested divergence (IGC SWWA.cpp "NoMask WA"): there NoMask instructions are
// predicated on "this thread has an active channel" (flag saved in an unused
// GRF around each straight-line run).
// Bisecting aid: only jmpis with ordinal in [lo, hi) are rewritten.
static long gCfLo = 0, gCfHi = LONG_MAX;
static std::string fusedControlFlow(const std::string &text) {
	std::vector<std::string> lines;
	std::istringstream input(text);
	for (std::string line; std::getline(input, line);)
		lines.push_back(line);
	std::vector<std::string> code = lines;
	for (auto &line : code)
		line = trimRight(stripComment(line));
	if (!lines.empty() && lines[0].find(":ud") != std::string::npos) // call marker: dispatched unfused
		return text;
	static const std::regex label(R"(^\s*(\w+):\s*$)");
	static const std::regex jump(R"(^\s*\(W(?:&(~?)(f\d\.\d))?\)\s+jmpi\s+(\w+)\s*(\{[^}]*\})?\s*$)");
	static const std::regex unsupported(R"(\b(brc|brd|call|calla|ret|halt)\b)");
	static const std::regex execution(R"(\((\d+)\|M(\d+)\))");
	std::map<std::string, size_t> labels;
	unsigned width = 0, eots = 0;
	bool any = false;
	for (size_t i = 0; i < code.size(); i++) {
		std::smatch m;
		if (std::regex_match(code[i], m, label)) {
			labels[m[1]] = i;
			continue;
		}
		if (code[i].find("jmpi") != std::string::npos) {
			if (!std::regex_match(code[i], jump))
				return text;
			any = true;
		}
		if (std::regex_search(code[i], unsupported))
			return text;
		if (code[i].find("EOT") != std::string::npos)
			eots++;
		// Dispatch width from masked instructions: NoMask sends (scratch
		// blocks) are SIMD16 even in SIMD8 kernels.
		static const std::regex noMaskLine(R"(^\s*\(W[)&])");
		if (!std::regex_search(code[i], noMaskLine) && std::regex_search(code[i], m, execution))
			width = std::max<unsigned>(width, std::stoul(m[1]) + std::stoul(m[2]));
	}
	if (!any || eots != 1 || (width != 8 && width != 16))
		return text;
	struct Jump {
		size_t at, to;
		std::string flag;
		bool inverse, back;
	};
	std::vector<Jump> jumps;
	std::set<size_t> skipped;
	std::set<std::string> forwardTargets;
	for (size_t i = 0; i < code.size(); i++) {
		std::smatch m;
		if (!std::regex_match(code[i], m, jump))
			continue;
		auto t = labels.find(m[3]);
		if (t == labels.end())
			return text;
		const long ordinal = static_cast<long>(jumps.size() + skipped.size());
		if (ordinal < gCfLo || ordinal >= gCfHi) {
			skipped.insert(i);
			continue;
		}
		Jump j {i, t->second, m[2], m[1] == "~", t->second < i};
		if (j.back && j.flag.empty())
			return text;
		if (!j.back)
			forwardTargets.insert(m[3]);
		jumps.push_back(j);
	}
	// Loops must be single-entry/single-exit for "while".
	for (const auto &l : jumps)
		if (l.back)
			for (const auto &j : jumps) {
				if (&j == &l)
					continue;
				const bool inSrc = j.at > l.to && j.at < l.at, inDst = j.to > l.to && j.to <= l.at;
				if (inSrc != inDst)
					return text;
			}
	const std::string n = std::to_string(width), w = " (" + n + "|M0) ", anyh = ".any" + n + "h";
	// Rewrite; JIPs are filled in once all joins are placed.
	struct Out {
		std::string text;
		enum Kind { Plain, Label, Goto, OurJoin, AppleJoin } kind = Plain;
		std::string uip;
	};
	std::vector<Out> o;
	static const std::regex appleJoin(R"(^\s*join\s.*)");
	unsigned nextLabel = 0;
	for (size_t i = 0; i < lines.size(); i++) {
		std::smatch m;
		if (std::regex_match(code[i], m, label)) {
			o.push_back({lines[i], Out::Label});
			if (forwardTargets.count(m[1]) && (i + 1 >= code.size() || !std::regex_match(code[i + 1], label)))
				o.push_back({"join" + w + "@", Out::OurJoin});
			continue;
		}
		if (std::regex_match(code[i], appleJoin)) {
			if (o.empty() || o.back().kind != Out::Label)
				o.push_back({"NYJ" + std::to_string(nextLabel++) + ":", Out::Label});
			o.push_back({lines[i], Out::AppleJoin});
			continue;
		}
		if (skipped.count(i) || !std::regex_match(code[i], m, jump)) {
			o.push_back({lines[i], Out::Plain});
			continue;
		}
		const std::string flag = m[2], target = m[3];
		const bool inverse = m[1] == "~";
		if (!flag.empty())
			o.push_back({"(W) and" + w + "(ne)" + flag + " null<1>:uw " + flag + "<0;1,0>:uw 0x1:uw", Out::Plain});
		const std::string pred = flag.empty() ? "" : "(" + std::string(inverse ? "~" : "") + flag + ") ";
		if (labels[target] < i)
			o.push_back({pred + "while" + w + target, Out::Plain});
		else
			o.push_back({pred + "goto" + w + "@ " + target, Out::Goto, target});
	}
	// A forward target with consecutive labels: the join goes after the last one.
	for (size_t k = 0; k + 1 < o.size(); k++)
		if (o[k].kind == Out::Label && o[k + 1].kind == Out::Label) {
			std::smatch m;
			std::string a = trimRight(o[k].text);
			if (std::regex_match(a, m, label) && forwardTargets.count(m[1]) &&
			    !(k + 2 < o.size() && o[k + 2].kind == Out::OurJoin)) {
				size_t e = k + 1;
				while (e + 1 < o.size() && o[e + 1].kind == Out::Label)
					e++;
				if (!(e + 1 < o.size() && (o[e + 1].kind == Out::OurJoin || o[e + 1].kind == Out::AppleJoin)))
					o.insert(o.begin() + static_cast<long>(e) + 1, Out {"join" + w + "@", Out::OurJoin});
			}
		}
	auto labelOf = [&](size_t k) -> std::string { // label right before line k
		for (size_t q = k; q-- > 0;) {
			if (o[q].kind != Out::Label)
				break;
			std::smatch m;
			std::string a = trimRight(o[q].text);
			if (std::regex_match(a, m, label))
				return m[1];
		}
		return "";
	};
	std::vector<size_t> joins;
	for (size_t k = 0; k < o.size(); k++)
		if (o[k].kind == Out::OurJoin || o[k].kind == Out::AppleJoin)
			joins.push_back(k);
	auto nextJoin = [&](size_t k) -> long {
		for (size_t q : joins)
			if (q > k)
				return static_cast<long>(q);
		return -1;
	};
	std::map<std::string, size_t> outLabels;
	for (size_t k = 0; k < o.size(); k++) {
		std::smatch m;
		std::string a = trimRight(stripComment(o[k].text));
		if (o[k].kind == Out::Label && std::regex_match(a, m, label))
			outLabels[m[1]] = k;
	}
	static const std::regex appleJip(R"(^(\s*(?:\([^)]*\)\s*)?(?:endif|join|goto|break|cont)\s+\(\d+\|M\d+\)\s+)(\w+)(.*)$)");
	// The jump condition is uniform (broadcast above), so a goto either keeps
	// every channel or parks all of them at the target: JIP = UIP, exactly
	// like the jmpi. Chaining through the next join instead would walk into
	// Apple's own goto/join constructs. Apple's JIPs stay untouched.
	for (size_t k = 0; k < o.size(); k++) {
		auto &e = o[k];
		if (e.kind == Out::Goto) {
			e.text.replace(e.text.find('@'), 1, e.uip);
			continue;
		}
		if (e.kind == Out::OurJoin) {
			const long q = nextJoin(k);
			std::string jip = q >= 0 ? labelOf(static_cast<size_t>(q)) : labelOf(k);
			if (jip.empty())
				return text;
			e.text.replace(e.text.find('@'), 1, jip);
		}
	}
	// NoMask WA: divergence depth from goto/join, if/endif and while regions.
	std::vector<int> delta(o.size() + 1, 0);
	static const std::regex ifRe(R"(^\s*(\([^)]*\)\s*)?if\s.*)"), endifRe(R"(^\s*endif\s.*)");
	static const std::regex gotoRe(R"(^\s*(\([^)]*\)\s*)?goto\s+\(\d+\|M\d+\)\s+\w+\s+(\w+).*)");
	static const std::regex whileRe(R"(^\s*(\([^)]*\)\s*)?while\s+\(\d+\|M\d+\)\s+(\w+).*)");
	std::vector<size_t> ifs;
	for (size_t k = 0; k < o.size(); k++) {
		std::smatch m;
		std::string a = trimRight(stripComment(o[k].text));
		if (std::regex_match(a, ifRe))
			ifs.push_back(k);
		else if (std::regex_match(a, endifRe) && !ifs.empty()) {
			delta[ifs.back() + 1]++, delta[k]--;
			ifs.pop_back();
		} else if (std::regex_match(a, m, gotoRe)) {
			auto t = outLabels.find(m[2]);
			if (t != outLabels.end() && t->second > k)
				delta[k + 1]++, delta[t->second]--;
		} else if (std::regex_match(a, m, whileRe)) {
			auto t = outLabels.find(m[2]);
			if (t != outLabels.end() && t->second < k)
				delta[t->second]++, delta[k + 1]--;
		}
	}
	// A GRF no instruction touches (send payloads and regions counted wide).
	std::set<int> used {0, 127};
	static const std::regex grf(R"(\br(\d+)\b)");
	for (const auto &e : o) {
		std::string a = stripComment(e.text);
		const bool send = a.find("send") != std::string::npos;
		for (std::sregex_iterator it(a.begin(), a.end(), grf), end; it != end; ++it) {
			const int r = std::stoi((*it)[1]);
			for (int k = r; k <= std::min(127, r + (send ? 15 : 3)); k++)
				used.insert(k);
		}
	}
	int spare = -1;
	for (int r = 126; r > 0; r--)
		if (!used.count(r)) {
			spare = r;
			break;
		}
	static const std::regex noMask(R"(^\s*\(W(&(~?)(f\d\.\d)(\.\w+)?)?\)\s*(.*)$)");
	static const std::regex control(R"(^\s*(\([^)]*\)\s*)?(if|else|endif|while|goto|join|jmpi|break|cont|halt|sync|nop)\b.*)");
	std::vector<std::string> result;
	int depth = 0;
	for (size_t k = 0; k < o.size();) {
		depth += delta[k];
		std::string a = trimRight(stripComment(o[k].text));
		auto plain = [&](size_t q) {
			std::string b = trimRight(stripComment(o[q].text));
			return o[q].kind == Out::Plain && !b.empty() && !std::regex_match(b, control);
		};
		if (spare < 0 || depth < 2 || !plain(k)) {
			result.push_back(o[k].text);
			k++;
			continue;
		}
		// Straight-line run [k, e).
		size_t e = k;
		int d = depth;
		while (e < o.size() && plain(e) && (e == k || (d += delta[e]) >= 2))
			e++;
		std::string span;
		for (size_t q = k; q < e; q++)
			span += stripComment(o[q].text) + "\n";
		std::string fx;
		for (const char *f : {"f1.1", "f1.0", "f0.1", "f0.0"}) {
			const std::string whole = std::string(f).substr(0, 2);
			if (span.find(f) == std::string::npos && !std::regex_search(span, std::regex("\\b" + whole + "(?![.\\d])")))
				fx = f;
			if (!fx.empty())
				break;
		}
		const std::string s = "r" + std::to_string(spare);
		bool open = false;
		for (size_t q = k; q < e; q++) {
			std::string b = trimRight(stripComment(o[q].text));
			std::smatch m;
			const bool eligible = !fx.empty() && std::regex_match(b, m, noMask) && b.find("EOT") == std::string::npos &&
			                      b.find("dbg0") == std::string::npos;
			if (!eligible) {
				result.push_back(o[q].text);
				continue;
			}
			if (!open) {
				result.push_back("(W) mov (1|M0) " + s + ".0<1>:uw " + fx + "<0;1,0>:uw");
				result.push_back("(W) mov (1|M0) " + fx + "<1>:uw 0x0:uw");
				result.push_back("cmp" + w + "(eq)" + fx + " null<1>:uw r0.0<0;1,0>:uw r0.0<0;1,0>:uw");
				open = true;
			}
			const std::string rest = m[5];
			static const std::regex opRe(R"(^(\w+)(?:\.\w+)?\s+\((\d+)\|M(\d+)\)\s*(?:\((\w+)\)(f\d\.\d))?.*)");
			std::smatch op;
			if (!std::regex_match(rest, op, opRe) || op[1].str().rfind("sel", 0) == 0 || op[1] == "csel") {
				result.push_back(o[q].text); // sel: a predicate would pick the source, not enable it
				continue;
			}
			const auto esc = [](const std::string &f) { return std::regex_replace(f, std::regex("\\."), "\\."); };
			if (m[1].matched) {
				// Predicated: clear (or set, if inverted) the predicate on the off thread only.
				const std::string fy = m[3];
				result.push_back("(W) mov (1|M0) " + s + ".1<1>:uw " + fy + "<0;1,0>:uw");
				result.push_back("(W&~" + fx + anyh + ") mov (1|M0) " + fy + "<1>:uw " + (m[2] == "~" ? "0xFFFF" : "0x0") + ":uw");
				result.push_back(o[q].text);
				result.push_back("(W&~" + fx + anyh + ") mov (1|M0) " + fy + "<1>:uw " + s + ".1<0;1,0>:uw");
				continue;
			}
			if (!op[5].matched) {
				result.push_back("(W&" + fx + anyh + ") " + rest);
				continue;
			}
			// Conditional modifier: Gen12 needs the predicate on the same flag.
			// Use that flag as the active mask, then restore the bits the
			// instruction does not write (and the whole flag on the off thread).
			const std::string fz = op[5];
			std::string body = std::regex_replace(rest, std::regex("\\b" + esc(fz) + "<0;1,0>"), s + ".1<0;1,0>");
			if (std::regex_search(body, std::regex("\\b" + esc(fz) + "<"))) {
				result.push_back(o[q].text);
				continue;
			}
			result.push_back("(W) mov (1|M0) " + s + ".1<1>:uw " + fz + "<0;1,0>:uw");
			result.push_back("(W) mov (1|M0) " + fz + "<1>:uw " + fx + "<0;1,0>:uw");
			result.push_back("(W&" + fz + anyh + ") " + body);
			const unsigned ex = std::stoul(op[2]), at = std::stoul(op[3]);
			const unsigned mask = (ex >= 16 ? 0xFFFFu : ((1u << ex) - 1) << at) & 0xFFFFu;
			if (mask != 0xFFFFu) {
				char hi[16], lo[16];
				snprintf(hi, sizeof(hi), "0x%X", mask);
				snprintf(lo, sizeof(lo), "0x%X", ~mask & 0xFFFFu);
				result.push_back("(W) mov (1|M0) " + s + ".2<1>:uw " + fz + "<0;1,0>:uw");
				result.push_back("(W) and (1|M0) " + s + ".2<1>:uw " + s + ".2<0;1,0>:uw " + hi + ":uw");
				result.push_back("(W) and (1|M0) " + s + ".3<1>:uw " + s + ".1<0;1,0>:uw " + lo + ":uw");
				result.push_back("(W) or (1|M0) " + fz + "<1>:uw " + s + ".2<0;1,0>:uw " + s + ".3<0;1,0>:uw");
			}
			result.push_back("(W&~" + fx + anyh + ") mov (1|M0) " + fz + "<1>:uw " + s + ".1<0;1,0>:uw");
		}
		if (open)
			result.push_back("(W) mov (1|M0) " + fx + "<1>:uw " + s + ".0<0;1,0>:uw");
		for (size_t q = k + 1; q < e; q++)
			depth += delta[q];
		k = e;
	}
	std::string out;
	for (auto &l : result)
		out += l + "\n";
	return out;
}

std::string nyTranslateText(const std::string &gen11, bool dropDbg0, const std::vector<int> &markBefore, int keepInstructions, bool pixelShader) {
	std::vector<std::string> lines;
	std::stringstream ss(gen11);
	for (std::string l; std::getline(ss, l);)
		lines.push_back(l);
	static const std::regex labelLine(R"(^\s*L\d+:\s*$)");
	auto isInstruction = [&](const std::string &l) {
		return !std::regex_match(l, labelLine) && l.find_first_not_of(" \t") != std::string::npos;
	};
	size_t lastEot = std::string::npos;
	for (size_t i = 0; i < lines.size(); i++)
		if (lines[i].find("EOT") != std::string::npos)
			lastEot = i;
	// Drop padding decoded past the final EOT, but keep functions placed after
	// it (instructions up to keepInstructions are referenced by offset).
	size_t keep = lastEot == std::string::npos ? lines.size() : lastEot + 1;
	for (size_t i = 0, n = 0; i < lines.size(); i++)
		if (isInstruction(lines[i]) && static_cast<int>(n++) < keepInstructions)
			keep = std::max(keep, i + 1);
	lines.resize(std::min(keep, lines.size()));
	Ctx ctx(lines);
	// Marker the kernel driver checks before it lets a kernel run on Gen12 (kNgMarker).
	std::string out = "(W)     mov (8|M0)               r127.0<1>:f   r127.0<8;8,1>:f {Compacted}\n";
	static const std::regex dbg0(R"(^\s*\(W\)\s+mov\s+\(1\|M0\)\s+dbg0\.0<1>:ud\s+0:\w+.*)");
	static const std::regex usesIp(R"((^|[^\w.])-?ip([^\w]|$))");
	int instruction = 0;
	unsigned jumps = 0;
	bool calls = false;
	for (size_t i = 0; i < lines.size(); i++) {
		const bool isInst = isInstruction(lines[i]);
		if (isInst) {
			JumpGroup g = jumpGroup(lines, i, jumps);
			if (g.lines) {
				if (jumps++ >= 0x10000)
					throw Fail {"too many calls"};
				calls |= g.lines == 4;
				for (size_t m = 0; m < markBefore.size(); m++)
					if (markBefore[m] > instruction && markBefore[m] < instruction + static_cast<int>(g.lines))
						throw Fail {"offset inside a call sequence"};
				for (size_t m = 0; m < markBefore.size(); m++)
					if (markBefore[m] == instruction) {
						char mark[96];
						snprintf(mark, sizeof(mark), "(W)     mov (1|M0)               null<1>:ud    0x%08X:ud\n", 0x4E470000U + static_cast<unsigned>(m));
						out += mark;
					}
				out += g.text + "\n";
				instruction += static_cast<int>(g.lines);
				i += g.lines - 1;
				continue;
			}
			if (std::regex_search(stripComment(lines[i]), usesIp))
				throw Fail {"unsupported ip use: " + trimRight(lines[i])};
			for (size_t m = 0; m < markBefore.size(); m++)
				if (markBefore[m] == instruction) {
					char mark[96];
					snprintf(mark, sizeof(mark), "(W)     mov (1|M0)               null<1>:ud    0x%08X:ud\n", 0x4E470000U + static_cast<unsigned>(m));
					out += mark;
				}
			instruction++;
		}
		if (dropDbg0 && std::regex_match(lines[i], dbg0))
			continue;
		ctx.line(static_cast<int>(i));
		out += convert(lines[i], ctx) + "\n";
	}
	if (gNyFuseSafeLoops)
		out = fuseSafeLoops(out);
	// Kernels that call functions get the :ud marker variant (kNgCallMarker):
	// the kernel driver then dispatches them unfused (see the header).
	if (calls)
		out.replace(0, out.find('\n'), "(W)     mov (8|M0)               r127.0<1>:ud  r127.0<8;8,1>:ud {Compacted}");
	if (!pixelShader)
		return out;
	// $NY_FUSED_CF, or /var/tmp/nymtl/fusedcf for daemons (no environment).
	// The file may hold "minLines maxLines jmpiLo jmpiHi" to bisect which
	// shaders (by size) and which jumps (by ordinal) break.
	static const bool fusedCf = getenv("NY_FUSED_CF") || access("/var/tmp/nymtl/fusedcf", F_OK) == 0;
	static long cfMin = 0, cfMax = LONG_MAX;
	static const bool cfLimits = [] {
		if (FILE *f = fopen("/var/tmp/nymtl/fusedcf", "r")) {
			if (fscanf(f, "%ld %ld %ld %ld", &cfMin, &cfMax, &gCfLo, &gCfHi) < 0)
				cfMin = 0;
			fclose(f);
		}
		return true;
	}();
	(void)cfLimits;
	long nLines = std::count(out.begin(), out.end(), '\n');
	if (fusedCf && nLines >= cfMin && nLines <= cfMax) {
		std::string cf = fusedControlFlow(out);
		if (cf != out)
			return cf;
	}
	return fuseSafePixelBranches(out);
}

bool nyTranslateGen11(const void *in, size_t inLen, std::vector<uint8_t> &out, std::string &err, std::string *gen12Text,
                      bool dropDbg0, std::vector<uint32_t> *offsets, bool pixelShader) {
	iga_context_t c11 = nullptr, c12 = nullptr;
	iga_context_options_t o11 = IGA_CONTEXT_OPTIONS_INIT(IGA_GEN11), o12 = IGA_CONTEXT_OPTIONS_INIT(IGA_GEN12p1);
	bool ok = false;
	try {
		if (iga_context_create(&o11, &c11) != IGA_SUCCESS || iga_context_create(&o12, &c12) != IGA_SUCCESS)
			throw Fail {"iga context"};
		iga_disassemble_options_t dopts = IGA_DISASSEMBLE_OPTIONS_INIT();
		char *text = nullptr;
		if (iga_context_disassemble(c11, &dopts, in, static_cast<uint32_t>(inLen), nullptr, nullptr, &text) != IGA_SUCCESS || !text)
			throw Fail {"gen11 disassembly: " + diagText(c11)};
		// Instruction index of each requested Gen11 offset (compacted = 8 bytes).
		std::vector<int> marks;
		int keep = 0;
		if (offsets)
			for (uint32_t want : *offsets) {
				const auto *b = static_cast<const uint8_t *>(in);
				uint32_t at = 0;
				int index = 0;
				while (at < want && at + 8 <= inLen) {
					uint32_t dw0;
					memcpy(&dw0, b + at, 4);
					at += (dw0 & (1U << 29)) ? 8 : 16;
					index++;
				}
				if (at != want)
					throw Fail {"offset " + std::to_string(want) + " is not an instruction boundary"};
				// The end of the code has no instruction to mark; it maps to the end.
				marks.push_back(want == inLen ? -1 : index);
				keep = std::max(keep, want == inLen ? index : index + 1);
			}
		const std::string g12 = nyTranslateText(text, dropDbg0, marks, keep, pixelShader && !offsets);
		if (gen12Text)
			*gen12Text = g12;
		iga_assemble_options_t aopts = IGA_ASSEMBLE_OPTIONS_INIT();
		aopts.encoder_opts = IGA_ENCODER_OPT_AUTO_DEPENDENCIES | IGA_ENCODER_OPT_AUTO_COMPACT;
		void *bits = nullptr;
		uint32_t size = 0;
		if (iga_context_assemble(c12, &aopts, g12.c_str(), &bits, &size) != IGA_SUCCESS || !bits)
			throw Fail {"gen12 assembly: " + diagText(c12)};
		if (size < sizeof(kNgMarker) || !nyIsMarker(bits)) {
			char hex[64];
			const uint8_t *b = static_cast<const uint8_t *>(bits);
			snprintf(hex, sizeof(hex), "%02x %02x %02x %02x %02x %02x %02x %02x", b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
			throw Fail {std::string("marker not encoded as expected: ") + hex};
		}
		out.assign(static_cast<uint8_t *>(bits), static_cast<uint8_t *>(bits) + size);
		// Instruction starts of the Gen12 code (bit 29: compacted, 8 bytes).
		std::vector<uint32_t> starts;
		for (uint32_t at = 0; at + 8 <= size;) {
			starts.push_back(at);
			uint32_t dw0;
			memcpy(&dw0, out.data() + at, 4);
			at += (dw0 & (1U << 29)) ? 8 : 16;
		}
		auto opcode = [&](uint32_t at) { return out[at] & 0x7F; };
		auto full = [&](uint32_t at) {
			uint32_t dw0;
			memcpy(&dw0, out.data() + at, 4);
			return !(dw0 & (1U << 29)) && at + 16 <= size;
		};
		auto imm = [&](uint32_t at) {
			uint32_t v;
			memcpy(&v, out.data() + at + 12, 4);
			return v;
		};
		auto setImm = [&](uint32_t at, int32_t v) { memcpy(out.data() + at + 12, &v, 4); };
		// Call/return distances (Gen12 jmpi: target = jmpi IP + src).
		constexpr uint8_t kAdd = 0x40, kJmpi = 0x20, kMov = 0x61;
		for (size_t k = 0; k < starts.size(); k++) {
			const uint32_t at = starts[k];
			if (!full(at) || opcode(at) != kAdd || (imm(at) & 0xFFFF0000U) != kNgJumpSentinel)
				continue;
			const uint32_t n = imm(at) & 0xFFFF;
			if (k == 0 || !full(starts[k - 1]) || opcode(starts[k - 1]) != kAdd || starts[k - 1] + 16 != at)
				throw Fail {"call sequence layout"};
			const uint32_t ip0 = starts[k - 1];
			uint32_t ret = ~0U, jump = ~0U;
			for (size_t j = k + 1; j < starts.size() && j <= k + 8 && jump == ~0U; j++) {
				const uint32_t p = starts[j];
				if (full(p) && opcode(p) == kAdd && imm(p) == (kNgReturnSentinel | n))
					ret = p;
				else if (full(p) && opcode(p) == kJmpi)
					jump = p;
			}
			if (jump == ~0U)
				throw Fail {"call sequence jmpi not found"};
			setImm(at, static_cast<int32_t>(ip0) - static_cast<int32_t>(jump));
			if (ret != ~0U)
				setImm(ret, static_cast<int32_t>(jump + 16) - static_cast<int32_t>(ret));
		}
		for (uint32_t at : starts)
			if (full(at) && opcode(at) == kAdd && ((imm(at) & 0xFFFF0000U) == kNgJumpSentinel || (imm(at) & 0xFFFF0000U) == kNgReturnSentinel))
				throw Fail {"call sequence sentinel left"};
		for (size_t m = 0; offsets && m < offsets->size(); m++) {
			if (marks[m] < 0) {
				(*offsets)[m] = size;
				continue;
			}
			uint32_t found = ~0U;
			for (uint32_t at : starts)
				if (found == ~0U && full(at) && opcode(at) == kMov && imm(at) == 0x4E470000U + m)
					found = at;
			if (found == ~0U)
				throw Fail {"offset marker not found"};
			(*offsets)[m] = found;
		}
		ok = true;
	} catch (const Fail &f) {
		err = f.why;
	}
	if (c11)
		iga_context_release(c11);
	if (c12)
		iga_context_release(c12);
	return ok;
}
