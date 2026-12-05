"""Compile the production sleep snapshot selection and compare all model/mode combinations.

Run with a host C++ compiler. Keep generated evidence under --output.
"""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]

def block(path):
    text = path.read_text(encoding="utf-8")
    return text[text.index("  const bool coverMode ="):text.index("  const auto sleepBitmap =")]

PREAMBLE = r"""
#include <cassert>
#include <cstdio>
#include "activities/reader/ReaderRefreshPolicy.h"
using reader_refresh::WakeTransition;
struct CrossPointSettings { enum { CUSTOM, COVER, COVER_CUSTOM, QUICK_RESUME }; };
struct Settings {
 int sleepScreen; bool magic, uc;
 bool supportsUc8279MagicFlash() { return uc; }
 bool isMagicFlash() { return magic; }
} SETTINGS;
struct GPIO { bool x3, preview; bool deviceIsX3() { return x3; }
 bool supportsReaderWakePreview() { return preview; } } gpio;
namespace BoardConfig { bool pro; bool isX4Pro() { return pro; } }
struct ActivityManager { bool valid;
 reader_refresh::WakeTextPage retainedReaderPage() { return {1,2,3,4,0,valid,WakeTransition::None}; }
} activityManager;
namespace wake_refresh_trace { template<class... T> void event(T...) {} }
int renderer, wakeMoonBackground;
namespace SleepActivity { bool copyMoonBackground(int, int, bool) { return true; } }
int frameWrites;
constexpr char COVER_WAKE_FRAME_FILE[]="cover";
bool saveSleepFrameBuffer(const char*) { ++frameWrites; return true; }
unsigned wakeFrameCrc() { return 123; }
struct Result { bool valid; WakeTransition transition; int writes;
 bool operator==(const Result& x) const { return valid==x.valid && transition==x.transition && writes==x.writes; }
};
"""

def function(name, code):
    return "Result " + name + "(bool stateSaved, bool isQuickResumeSleep, bool fromTimeout) {\nframeWrites=0;\n" + code + "\nreturn {wakeTextPage.valid, wakeTextPage.transition, frameWrites};\n}\n"

MAIN = r"""
int main() {
 unsigned combinations=0, changed=0;
 for (int model=0;model<3;++model)
 for (int mode=0;mode<4;++mode)
 for (int magic=0;magic<2;++magic)
 for (int uc=0;uc<2;++uc)
 for (int preview=0;preview<2;++preview)
 for (int quick=0;quick<2;++quick)
 for (int timeout=0;timeout<2;++timeout)
 for (int state=0;state<2;++state)
 for (int page=0;page<2;++page) {
   gpio={model==0, bool(preview)}; BoardConfig::pro=model==1;
   SETTINGS={mode,bool(magic),bool(uc)}; activityManager.valid=page;
   const auto old=previous(state,quick,timeout), now=current(state,quick,timeout);
   const bool customX3=model==0 && mode==CrossPointSettings::CUSTOM && !quick && state && page && preview;
   if (customX3) {
     assert(!old.valid); assert(now.valid && now.transition==WakeTransition::Cover && now.writes==1);
     ++changed;
   } else { assert(old==now); }
   if (now.valid && quick) assert(now.transition==WakeTransition::Moon);
   if (now.valid && model==1 && mode==CrossPointSettings::CUSTOM && !quick) {
     assert(magic && uc && !timeout && now.transition==WakeTransition::CustomMono);
   }
   ++combinations;
 }
 assert(changed>0);
 printf("PASS: %u combinations, %u X3 Custom cases corrected; all other routes unchanged\n",combinations,changed);
}
"""

if __name__ == "__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before",type=Path,required=True,help="Previous main.cpp")
    parser.add_argument("--output",type=Path,required=True)
    args=parser.parse_args()
    args.output.mkdir(parents=True,exist_ok=True)
    source=args.output/"wake-modes.cpp"
    source.write_text(PREAMBLE+function("previous",block(args.before))+function("current",block(ROOT/"src/main.cpp"))+MAIN)
    program=args.output/"wake-modes"
    subprocess.run(["g++","-std=c++17","-Wall","-Wextra","-I"+str(ROOT/"src"),str(source),"-o",str(program)],check=True)
    result=subprocess.run([str(program)],check=True,capture_output=True,text=True)
    (args.output/"result.txt").write_text(result.stdout)
    print(result.stdout,end="")
