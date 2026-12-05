"""Compile the production navigation/footer with mocked hardware and screen output."""
import pathlib,subprocess,argparse
ROOT=pathlib.Path(__file__).resolve().parents[1]
def function(text,signature):
 start=text.index(signature);end=text.index('{',start);depth=1;i=end+1
 while depth:
  depth+=(text[i]=='{')-(text[i]=='}');i+=1
 return text[start:i]
def run(output):
 output.mkdir(parents=True,exist_ok=True)
 header=(ROOT/'src/util/ButtonNavigator.h').read_text().replace('#pragma once','').replace('#include "MappedInputManager.h"','')
 nav=(ROOT/'src/util/ButtonNavigator.cpp').read_text().replace('#include "ButtonNavigator.h"','')
 code=r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <functional>
#include <string>
#include <initializer_list>
enum class StrId {STR_BACK,STR_DIR_LEFT,STR_DIR_RIGHT,STR_DIR_UP,STR_DIR_DOWN};
struct I18n {static I18n& getInstance(){static I18n i;return i;}
 const char* get(StrId id){static const char* names[]={"Back","Left","Right","Up","Down"};return names[int(id)];}};
unsigned now=0; unsigned millis(){return now;}
class MappedInputManager { public:
 enum class Button {Back,Confirm,Left,Right,Up,Down,NavNext,NavPrevious};
 bool remote=false;int pressed=-1,released=-1,held=-1;unsigned heldTime=0;
 bool hasRemoteClick()const{return remote;}
 bool wasPressed(Button b)const{return pressed==int(b);}
 bool wasReleased(Button b)const{return released==int(b);}
 bool isPressed(Button b)const{return held==int(b);}
 unsigned getHeldTime()const{return heldTime;}
 struct Labels {const char *btn1,*btn2,*btn3,*btn4;};
 Labels mapLabels(const char* a,const char* b,const char* c,const char* d)const{return {a,b,c,d};}
};
struct GPIO {bool known=false,edge=false;bool isXteinkDevice()const{return known;}bool hasEdgeSideButtons()const{return edge;}} gpio;
namespace BoardConfig {bool classic=false;bool isX4Classic(){return classic;}}
struct Gui {const char *previous=nullptr,*next=nullptr;
 void drawButtonHints(int,const char*,const char*,const char* c,const char* d){previous=c;next=d;}} GUI;
'''
 code+=next(line for line in (ROOT/'lib/I18n/I18n.h').read_text().splitlines() if line.startswith('#define tr(id)'))+'\n'
 code+=header+'\n'+nav
 code+=r'''
class UiTabListActivity {public:int fallback=0;void navigateButtons(){++fallback;}};
class TextSettingsActivity:public UiTabListActivity {public:
 MappedInputManager mappedInput;ButtonNavigator buttonNavigator;int pos=0,tab=0;
 int listCount()const{return 3;}int ringPos()const{return pos;}
 void moveRingTo(int p){pos=p;}void switchTab(int d){tab=(tab+d+4)%4;}
 void navigateButtons();
 int renderer=0;const char* confirmLabelText()const{return "Select";}void drawFooter();
};
'''
 code+=function((ROOT/'src/activities/settings/TextSettingsActivity.cpp').read_text(),'void TextSettingsActivity::navigateButtons()')
 code+='\n'+function((ROOT/'src/activities/settings/TextSettingsActivity.cpp').read_text(),'void TextSettingsActivity::drawFooter()')
 code+=r'''
int main(){
 using B=MappedInputManager::Button;int cases=0;
 for(int model=0;model<5;++model){
  gpio.known=model==0||model==1;gpio.edge=model==0||model==2||model==3;BoardConfig::classic=model==2;
  TextSettingsActivity footer;footer.drawFooter();
  assert(std::string(GUI.previous)==(model==1?"Left":"Up"));
  assert(std::string(GUI.next)==(model==1?"Right":"Down"));
  for(int raw=2;raw<=5;++raw){
   TextSettingsActivity s;ButtonNavigator::setMappedInputManager(s.mappedInput);
   s.mappedInput.pressed=raw;s.mappedInput.held=raw;s.navigateButtons();
   if(model>=3){assert(s.fallback==1);++cases;continue;}
   const bool tabs=(model==1)?raw<=3:raw>=4;const bool forward=raw==3||raw==5;
   assert(s.pos==(tabs?0:(forward?1:3)));assert(s.tab==(tabs?(forward?1:3):0));
   s.mappedInput.pressed=-1;s.mappedInput.heldTime=600;now=1000;s.navigateButtons();
   assert(s.pos==(tabs?0:2));assert(s.tab==(tabs?2:0));
   s.mappedInput.held=-1;s.mappedInput.released=raw;s.navigateButtons();
   assert(s.pos==(tabs?0:2));assert(s.tab==(tabs?2:0));
   ++cases;
  }
  TextSettingsActivity remote;remote.mappedInput.remote=true;ButtonNavigator::setMappedInputManager(remote.mappedInput);remote.navigateButtons();assert(remote.fallback==1);++cases;
 }
 printf("PASS: %d model/direction/remote cases, press/hold/release, independent axes, wraparound and 5 translated footers\n",cases);
}
'''
 p=output/'settings-tab-buttons.cpp';p.write_text(code)
 subprocess.run(['g++','-std=c++17',str(p),'-o',str(output/'settings-tab-buttons')],check=True)
 r=subprocess.run([str(output/'settings-tab-buttons')],text=True,capture_output=True,check=True)
 (output/'result.txt').write_text(r.stdout);print(r.stdout,end='')
if __name__=='__main__':
 a=argparse.ArgumentParser();a.add_argument('--output',type=pathlib.Path,required=True);run(a.parse_args().output)
