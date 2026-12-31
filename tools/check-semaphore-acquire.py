#!/usr/bin/env python3
"""The second-generation console semaphore acquire (engines/puller.cpp, ProcessSemaphoreTriggerMethod): what waits, and in which order.

The branch is taken from the source and run against stand-ins for what is around it: an acquire met without a drain
passes at once; one that is not drains, looks again, registers its waiter before the fences run, and suspends the
channel only if neither the fences nor a release latched meanwhile met it."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
s = (root / 'Eglantine/src/video_core/engines/puller.cpp').read_text()


def braces(start):
    """The text inside the braces that open at or after `start`."""
    begin = end = s.index('{', start) + 1
    depth = 1
    while depth:
        depth += (s[end] == '{') - (s[end] == '}')
        end += 1
    return s[begin:end - 1]


body = braces(s.index('    } else if (g_nx2_ampere) {', s.index('void Puller::ProcessSemaphoreTriggerMethod')) + 6)
matches = 'bool Puller::PendingAcquire::Matches(u32 current) const {' + braces(s.index('bool Puller::PendingAcquire::Matches(')) + '}\n'
checks = 'enum class AcquireCheck {' + braces(s.index('enum class AcquireCheck')) + '};\n'
code = r'''
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
using u32=unsigned;using u64=unsigned long long;using GPUVAddr=uint64_t;
#define LOG_ERROR(...) ((void)0)
namespace Common { using HostClock=std::chrono::steady_clock; }
static std::string order; // what happened, a letter each
struct Stat {}; struct Stats {Stat by_queued,passed,trigger_not_met,trigger_not_met_twice,drained;};
namespace VideoCommon {
inline Stats g_acquire_stats; inline void Count(Stat&){}
namespace Nx2Profile { enum class Counter { AcquireChecks, AcquireWaits }; inline void Add(Counter,unsigned) {} }
namespace Nx2FastDraw { inline void NoteSync(){} }
struct GpuSplit { static GpuSplit& Get(){static GpuSplit g;return g;} void NoteSync(u64 r){assert(r==5);order+='q';} };
}
enum class GpuSemaphoreOperation : u32 { AcquireEqual=1,AcquireGequal=4,AcquireMask=8 };
CHECKS
static AcquireCheck answer; static u32 word_before,word_after; static bool latch,mapped=true,full;
static u32 storage;
struct Memory {
 std::optional<GPUVAddr> GpuToCpuAddress(GPUVAddr a){return mapped?std::optional{a}:std::nullopt;}
 unsigned char* GetPointer(GPUVAddr){return reinterpret_cast<unsigned char*>(&storage);}
 template<class T>T Read(GPUVAddr){order+='m';return word_after;}
};
struct Rasterizer {void ReleaseFences(){order+='f';}};
struct Channel {int bind_id{};};
struct DmaPusher {Memory memory_manager;Rasterizer raster;Rasterizer* rasterizer=&raster;std::atomic<u32> suspensions{};Channel channel_state;};
constexpr int FenceWrites=0;
template<class F>void OnBack(F f,int){order+='b';f();}
void DrainBack(){order+='d';}
void ReleaseFences(DmaPusher& d){d.rasterizer->ReleaseFences();}
u32 ReadSemaphoreWord(DmaPusher&,GPUVAddr){const bool fenced=order.find('f')!=std::string::npos;order+='r';return fenced?word_after:word_before;}
struct Nx2SemaphoreWaiters {
 static constexpr int MaxWaiters=1;
 static Nx2SemaphoreWaiters& Get(){static Nx2SemaphoreWaiters w;return w;}
 bool Add(void*,GPUVAddr,u32,u32,u32*){order+='a';return !full;}
 bool Latched(void*){return latch;}
 void Remove(void*){order+='x';}
};
struct Puller {
 struct PendingAcquire {
  GPUVAddr address;u32 value,operation;Common::HostClock::time_point since,last_fences,last_drain;bool reported;
  bool Matches(u32 current)const;
 };
 struct {struct {GPUVAddr SemaphoreAddress(){return 0x1000;}}semaphore_address;u32 semaphore_sequence=7;}regs;
 std::optional<PendingAcquire> pending_acquire;
 AcquireCheck CheckWithoutDrain(DmaPusher&,const PendingAcquire&,u64& release){order+='c';release=5;return answer;}
 void VerifyWithoutDrain(DmaPusher&,const PendingAcquire&,AcquireCheck){}
 void Run(DmaPusher& dma_pusher,GpuSemaphoreOperation op){
BODY
 }
};
MATCHES
int main(){
 using Op=GpuSemaphoreOperation;
 const auto run=[](Op op,AcquireCheck a,u32 before,u32 after,bool latched,const char* wanted,bool waits){
  order.clear();answer=a;word_before=before;word_after=after;latch=latched;
  DmaPusher dma;Puller p;p.Run(dma,op);
  if(order!=wanted||p.pending_acquire.has_value()!=waits||dma.suspensions!=unsigned(waits)){
   __builtin_printf("op %u: %s, expected %s, waits %d\n",u32(op),order.c_str(),wanted,int(p.pending_acquire.has_value()));std::exit(1);
  }
 };
 for(auto op:{Op::AcquireEqual,Op::AcquireGequal,Op::AcquireMask}){
  run(op,AcquireCheck::Met,0,0,false,"c",false);
  run(op,AcquireCheck::MetByQueued,0,0,false,"cq",false);
  run(op,AcquireCheck::Drain,7,0,false,"cdr",false);     // met once the queued work ran
  run(op,AcquireCheck::Drain,0,0,false,"cdrafr",true);   // registered before the fences, then suspended
  run(op,AcquireCheck::NotMet,0,0,false,"cdrafr",true);
  run(op,AcquireCheck::NotMet,0,7,false,"cdrafrx",false); // the fences met it
  run(op,AcquireCheck::NotMet,0,0,true,"cdrafx",false);   // a release did, and was overwritten since
 }
 run(Op::AcquireGequal,AcquireCheck::Drain,8,0,false,"cdr",false);
 run(Op::AcquireEqual,AcquireCheck::Drain,8,8,false,"cdrafr",true);
 full=true;run(Op::AcquireEqual,AcquireCheck::Drain,0,0,false,"cdrafr",true);full=false;
 mapped=false;run(Op::AcquireEqual,AcquireCheck::Drain,0,0,false,"cdrfr",true);mapped=true;
 run(Op(99),AcquireCheck::Drain,0,0,false,"",false);
}
'''.replace('CHECKS', checks).replace('BODY', body).replace('MATCHES', matches)
with tempfile.TemporaryDirectory(prefix='semaphore-acquire-') as temp:
    p = Path(temp)
    (p / 'check.cpp').write_text(code)
    subprocess.run(['clang++-18', '-std=c++20', '-O1', '-g', '-fsanitize=address,undefined', str(p / 'check.cpp'), '-o', str(p / 'check')], check=True)
    subprocess.run([str(p / 'check')], check=True)
print('Semaphore acquire: met at once, by queued work, after the drain, by the fences or a latched release; else registered, then suspended PASS')
