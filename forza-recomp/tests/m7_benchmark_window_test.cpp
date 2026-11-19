#include "../src/platform/m7_benchmark_window.h"
#include <cassert>
#include <thread>
using namespace fh1_m7_window;
int main() {
    {
        Publisher p; Snapshot s; s.start_ns=99;
        assert(!p.Read(2,sizeof(s),&s) && s.start_ns==99);
        assert(!p.Read(1,sizeof(s)-1,&s) && s.start_ns==99);
        assert(!p.Read(1,sizeof(s),nullptr));
        assert(p.Read(1,sizeof(s),&s) && s.phase==0 && s.generation==0);
        p.Begin(100); assert(p.Read(1,sizeof(s),&s) && s.phase==1 && s.generation==1 && s.start_ns==100 && !s.end_ns);
        p.End(true,60100); assert(p.Read(1,sizeof(s),&s) && s.phase==2 && s.end_ns==60100);
        p.Begin(70000); assert(p.Read(1,sizeof(s),&s) && s.generation==2 && s.start_ns==70000);
        p.End(false,0); assert(p.Read(1,sizeof(s),&s) && !s.valid && s.phase==3);
    }
    {
        Publisher p; Snapshot s; p.generation.store(UINT64_MAX); p.Begin(100);
        assert(p.Read(1,sizeof(s),&s) && !s.valid); // no generation wrap
    }
    {
        Publisher p; Snapshot s; p.Begin(100); p.Begin(101);
        assert(p.Read(1,sizeof(s),&s) && !s.valid); // duplicate active publication
    }
    {
        Publisher p; Snapshot s; p.sequence.store(UINT64_MAX-1); p.Begin(100);
        assert(p.Read(1,sizeof(s),&s) && !s.valid); // sequence cannot wrap and resurrect a snapshot
    }
    {
        Publisher p; Snapshot s; p.writer.test_and_set(); p.Begin(100);
        assert(p.Read(1,sizeof(s),&s) && !s.valid); // contested writer never waits
        p.writer.clear();
    }
    {
        Publisher p; Snapshot s; p.sequence.store(1);
        assert(!p.Read(1,sizeof(s),&s)); // in-progress snapshot is not guessed
    }
    {
        Publisher p; p.Begin(100); p.End(true,101);
        std::thread reader([&] {
            for (unsigned i=0;i<10000;++i) {
                Snapshot s;
                if (!p.Read(1,sizeof(s),&s)) continue;
                assert(s.valid && s.start_ns==s.generation*100);
                assert((s.phase==1 && !s.end_ns) || (s.phase==2 && s.end_ns==s.start_ns+1));
            }
        });
        for (uint64_t i=2;i<=1000;++i) { p.Begin(i*100); p.End(true,i*100+1); }
        reader.join(); Snapshot s; assert(p.Read(1,sizeof(s),&s) && s.generation==1000);
    }
}
