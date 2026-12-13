#!/usr/bin/env python3
"""Exercise the production depth-group decoder with ASan/UBSan, without a GPU."""
import pathlib
import subprocess
import tempfile

source = (pathlib.Path(__file__).resolve().parents[1] / 'NootedYellow/kern_vf_video.cpp').read_text()
def function(signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]

harness = r'''
#include <cstdint>
#include <cstring>
#include <cassert>
#include <vector>
#include <cstdio>
#define SYSLOG(...) ((void)0)
void proc_selfname(char *, unsigned) {}
'''
harness += function('static uint32_t iclCommandLength')
harness += r'''
struct Test {
    const uint32_t *batch; uint32_t len, id=1, prev[2]={~0U,~0U}, noopRun=0, lastCmd=~0U;
    bool backed=true, refused=false;
    struct { uint32_t at, from, gap, count, out[32]; } dsShift {};
    uint32_t reserved=0;
    uint32_t writtenAt=~0U; std::vector<uint32_t> written, edited;
    bool writable(uint64_t) const { return backed; }
    bool refuse(const char *, uint32_t) { refused=true; return false; }
    bool block(uint32_t at, const uint32_t *v, uint32_t n) {
        assert(at+n<=len && n<=32); writtenAt=at; written.assign(v,v+n); return true;
    }
    bool noop(uint32_t at,uint32_t n) { assert(at+n<=len); if(edited.empty())edited.assign(batch,batch+len); for(unsigned i=0;i<n;i++)edited[at+i]=0; return true; }
    bool rewrite(uint32_t at,uint32_t value) { assert(at<len); if(edited.empty())edited.assign(batch,batch+len); edited[at]=value; return true; }
'''
harness += function('static void pcFix') + function('uint32_t stencilGap') + function('uint32_t depthGroup')
harness += r'''
};
std::vector<uint32_t> group(unsigned before, unsigned between, unsigned after) {
    std::vector<uint32_t> b(before,0);
    const uint32_t d[]={0x78050006,0x380c0fff,0x4505d000,0,0x07fc3ff0,10,0,128};
    const uint32_t s[]={0x78060003,0x828007ff,0x4525d000,0,64};
    b.insert(b.end(),d,d+8);b.insert(b.end(),between,0);b.insert(b.end(),s,s+5);
    b.insert(b.end(),after,0);b.push_back(0x05000000);return b;
}
int main() {
    // Gecko separates depth and stencil with two NOOPs. One following NOOP
    // supplies the last dword; the next BB_END must not be consumed.
    auto b=group(0,2,1); Test t{b.data(),(uint32_t)b.size()};
    assert(t.depthGroup(0)==16 && !t.refused);
    assert(t.written[0]==0x78050006 && t.written[8]==0x78060006);
    assert((t.written[9]&0x1ffff)==1023 && t.written[10]==0x4525d000);
    assert(t.written[12]==0x03fe07fe && b.back()==0x05000000);
    // Leading padding may supply expansion room as well.
    b=group(3,0,0);t=Test{b.data(),(uint32_t)b.size()};t.noopRun=3;
    assert(t.depthGroup(3)==13 && t.writtenAt==0 && t.written.size()==16);
    // Padding longer than a rewrite block must remain outside that block.
    b=group(64,2,64);t=Test{b.data(),(uint32_t)b.size()};t.noopRun=64;
    assert(t.depthGroup(64)>0 && !t.refused && t.written.size()<=32);
    // No expansion room must fail safely, without modifying the following command.
    b=group(0,0,0);t=Test{b.data(),(uint32_t)b.size()};
    assert(t.depthGroup(0)==0 && t.refused && t.written.empty() && t.edited.empty());
    // A truncated stencil must be rejected rather than reading its payload.
    b=group(0,2,1);b.resize(12);t=Test{b.data(),(uint32_t)b.size()};
    t.depthGroup(0);
    // Exhaustive padding arrangements include a batch ending in NOOPs.
    for(unsigned a=0;a<5;a++)for(unsigned m=0;m<5;m++)for(unsigned z=0;z<5;z++) {
        b=group(a,m,z);t=Test{b.data(),(uint32_t)b.size()};t.noopRun=a;
        t.depthGroup(a);b.pop_back();t=Test{b.data(),(uint32_t)b.size()};t.noopRun=a;t.depthGroup(a);
    }
    // Firefox GPU Helper: a state-only batch starting with DEPTH, 2 NOOPs,
    // STENCIL, PS... CONSTANT_VS, NOOP NOOP, BB_END. The state moves down one
    // dword into the trailing NOOPs; BB_END stays where it was.
    {
        std::vector<uint32_t> f={0x78050006,0x380c0fff,0x4405b000,0,0x07fc3ff0,10,0,0x80,0,0,
            0x78060003,0x828007ff,0x4425b000,0,0x40,
            0x7820000a,0x19540,0,0x84000000,0,0,0x1f800003,0x20002,0,0,0x195c0,0,
            0x784f0000,0x80000100,0x78140000,0x80000004,0x78130002,0,0x20000,0x02004808,
            0x781f0004,0x30400820,0,0,~0U,~0U,0x78500003,0x10000,0,0,0,
            0x78150009,0,0,0,0,0,0,0,0,0,0,0,0,0x05000000};
        t=Test{f.data(),(uint32_t)f.size()};
        assert(t.depthGroup(0)==15 && !t.refused && t.written.empty());
        assert(t.dsShift.count==16 && t.dsShift.from==15 && t.dsShift.gap==57 && t.reserved==58);
        std::vector<uint32_t> r(f);   // apply(): out + [from, gap) at `at`
        std::copy(t.dsShift.out,t.dsShift.out+16,r.begin());
        std::copy(f.begin()+15,f.begin()+57,r.begin()+16);
        assert(r[8]==0x78060006 && r[16]==0x7820000a);
        unsigned k=0,cmds=0; while(r[k]!=0x05000000){k+=r[k]?iclCommandLength(r[k]):1;cmds++;}
        assert(k==59 && cmds==10 && r[58]==0 && r[47]==0x78150009);
        // A draw before the next NOOPs keeps the old refusal.
        f[41]=0x7b000005; t=Test{f.data(),(uint32_t)f.size()};
        assert(t.depthGroup(0)==0 && t.refused && !t.dsShift.count);
    }
    puts("ICL depth regression cases passed");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    cpp=pathlib.Path(tmp)/'test.cpp'; cpp.write_text(harness)
    exe=pathlib.Path(tmp)/'test'
    subprocess.run(['clang++','-std=c++17','-g','-fsanitize=address,undefined',str(cpp),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
