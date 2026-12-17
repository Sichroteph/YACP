"""Host regression for production settings/default-loading and panel-gated Magic Flash."""
import argparse
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]

def function(text, signature):
    start=text.index(signature)
    body=text.index('{',start)
    depth=1;end=body+1
    while depth:
        depth += (text[end]=='{')-(text[end]=='}')
        end+=1
    return text[start:end]

PREAMBLE=r'''
#include <ArduinoJson.h>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <mutex>
#include <string>
#include "activities/reader/ReaderRefreshPolicy.h"
#define LOG_ERR(...) ((void)0)
namespace BoardConfig {
 enum class Board { XteinkX4, Pro, Classic, Other };
 enum class DisplayController { UC8253, UC8279, UC8179 };
 struct Config { Board board; DisplayController displayController; uint8_t displayControllerVariant; } ACTIVE;
 bool isX4Pro() { return ACTIVE.board==Board::Pro; }
 bool isX4Classic() { return ACTIVE.board==Board::Classic; }
}
struct GPIO { bool x3; bool deviceIsX3() const { return x3; } } gpio;
struct FakeStorage {
 bool fileExists=false; std::string json; unsigned saves=0;
 bool exists(const char*) const { return fileExists; }
} Storage;
enum class SettingType { ENUM, TOGGLE, VALUE };
class CrossPointSettings;
struct SettingInfo {
 const char* key; uint8_t CrossPointSettings::*valuePtr; SettingType type; unsigned count;
 struct Range { int min=0,max=255; } valueRange;
 struct Labels { unsigned count; unsigned size() const { return count; } };
 Labels enumLabels() const { return {count}; }
};
class CrossPointSettings {
 public:
'''
CLASS_END=r'''
 std::mutex storeMutex;
 bool resaveRequested=false;
 static const char* getFilePath() { return "/.crosspoint/settings.json"; }
 static uint8_t defaultRefreshAction();
 bool supportsUc8279MagicFlash() const;
 bool supportsMagicFlash() const;
 bool isMagicFlash() const;
 bool isTextAntiAliasingEnabled() const;
 uint8_t getRefreshFrequencySetting() const;
 int getRefreshFrequency() const;
 bool fromJson(JsonVariantConst);
 bool loadFromFile();
 bool readDocFromFile(const char*,JsonDocument& doc) {
   return Storage.fileExists && !deserializeJson(doc,Storage.json);
 }
 bool saveToFile() const {
   ++Storage.saves;Storage.fileExists=true;
   JsonDocument doc;doc["refreshAction"]=refreshAction;doc["refreshFrequency"]=refreshFrequency;doc["textAntiAliasing"]=textAntiAliasing;
   Storage.json.clear();serializeJson(doc,Storage.json);return true;
 }
};
CrossPointSettings* selected;
#define SETTINGS (*selected)
template<class Visitor> void forEachBaseSetting(Visitor visit) {
 visit(SettingInfo{"refreshAction",&CrossPointSettings::refreshAction,SettingType::ENUM,3});
 visit(SettingInfo{"refreshFrequency",&CrossPointSettings::refreshFrequency,SettingType::ENUM,CrossPointSettings::REFRESH_FREQUENCY_COUNT});
 visit(SettingInfo{"textAntiAliasing",&CrossPointSettings::textAntiAliasing,SettingType::TOGGLE,2});
}
struct GfxRenderer {
 struct Caps { bool supported() const { return true; } };
 Caps grayscaleCapabilities() const { return {}; }
};
'''
MAIN=r'''
struct Model { const char* name; BoardConfig::Board board; bool x3; BoardConfig::DisplayController controller; uint8_t variant; };
unsigned checks=0;
void run(const Model& model,int mode,int frequency,int aa,bool migrated=false) {
 using namespace BoardConfig;
 // Pro starts before the existing panel probe, so default selection must not
 // discard its request merely because the panel is not identified yet.
 ACTIVE={model.board,DisplayController::UC8179,0};
 ACTIVE.board=model.board;
 if(model.board!=Board::Pro) { ACTIVE.displayController=model.controller;ACTIVE.displayControllerVariant=model.variant; }
 else { ACTIVE.displayController=DisplayController::UC8179;ACTIVE.displayControllerVariant=0; }
 gpio.x3=model.x3;
 Storage=FakeStorage{};
 Storage.fileExists=mode!=-2;
 JsonDocument doc;
 if(mode>=0)doc["refreshAction"]=mode;
 if(frequency>=0)doc["refreshFrequency"]=frequency;
 if(aa>=0)doc["textAntiAliasing"]=aa;
 if(migrated)doc["yacpMigrationSchema"]=1;
 serializeJson(doc,Storage.json);
 CrossPointSettings settings;selected=&settings;
 bootSettings();
 const int expectedMode=mode>=0?mode:(model.x3||model.board==Board::Pro?2:0);
 const int expectedFrequency=mode==-2||frequency<0?3:frequency;
 const int expectedAA=mode==-2||aa<0?1:aa;
 assert(settings.refreshAction==expectedMode);
 assert(settings.refreshFrequency==expectedFrequency && settings.textAntiAliasing==expectedAA);
 if(mode==-2)assert(Storage.saves==(model.x3||model.board==Board::Pro?1u:0u));
 if(model.board==Board::Pro)assert(!settings.isMagicFlash());
 ACTIVE={model.board,model.controller,model.variant};
 const bool supported=model.x3||((model.board==Board::Pro||model.board==Board::XteinkX4)&&model.controller==DisplayController::UC8279&&model.variant==0x68);
 const bool magic=supported&&(expectedMode==1||expectedMode==2);
 assert(settings.isMagicFlash()==magic);
 const int frequencies[]={1,5,10,15,30,std::numeric_limits<int>::max(),60};
 assert(settings.getRefreshFrequency()==(magic?1:frequencies[expectedFrequency]));
 assert(settings.isTextAntiAliasingEnabled()==(!magic&&expectedAA));
 assert(settings.refreshFrequency==expectedFrequency && settings.textAntiAliasing==expectedAA);
 GfxRenderer renderer;
 for(int counter:{1,2,15})assert(needsPeriodicReinforcement(renderer,counter,true)==magic);
 assert(!needsPeriodicReinforcement(renderer,0,true));
 assert(!needsPeriodicReinforcement(renderer,1,false));
 ++checks;
}
int main() {
 using namespace BoardConfig;
 const Model models[]={
  {"X3",Board::XteinkX4,true,DisplayController::UC8253,0},
  {"Pro supported",Board::Pro,false,DisplayController::UC8279,0x68},
  {"Pro other LUT",Board::Pro,false,DisplayController::UC8279,0x67},
  {"Pro other controller",Board::Pro,false,DisplayController::UC8179,0},
  {"Original X4 supported",Board::XteinkX4,false,DisplayController::UC8279,0x68},
  {"Original X4 other",Board::XteinkX4,false,DisplayController::UC8179,0},
  {"Classic",Board::Classic,false,DisplayController::UC8179,0},
  {"Other",Board::Other,false,DisplayController::UC8179,0}
 };
 for(const auto& model:models) {
  run(model,-2,-1,-1);
  for(int mode=-1;mode<=2;++mode)
   for(int freq=-1;freq<=6;++freq)
    for(int aa=-1;aa<=1;++aa)run(model,mode,freq,aa);
  // A malformed existing file must not be overwritten by fresh defaults.
  ACTIVE={model.board,model.controller,model.variant};gpio.x3=model.x3;
  Storage=FakeStorage{};Storage.fileExists=true;Storage.json="not JSON";
  CrossPointSettings broken;selected=&broken;bootSettings();
  assert(broken.refreshAction==CrossPointSettings::REFRESH_FULL && Storage.saves==0);
  ++checks;
  // The valid native JSON produced by migration retains each explicit mode.
  for(int mode=0;mode<=2;++mode)run(model,mode,4,1,true);
 }
 printf("PASS: %u settings/model cases; missing files, missing keys, explicit/migrated choices, pre-probe Pro and unsupported panels; text-page cadence checked\n",checks);
}
'''

def run(output):
    cpp=(ROOT/'src/CrossPointSettings.cpp').read_text(encoding='utf-8')
    header=(ROOT/'src/CrossPointSettings.h').read_text(encoding='utf-8')
    main=(ROOT/'src/main.cpp').read_text(encoding='utf-8')
    persist=(ROOT/'lib/Serialization/PersistableStore.h').read_text(encoding='utf-8')
    utils=(ROOT/'src/activities/reader/ReaderUtils.h').read_text(encoding='utf-8')
    enums='\n'.join(re.search(r'enum '+name+r'\s*\{[^}]*\};',header).group() for name in ('REFRESH_FREQUENCY','REFRESH_ACTION'))
    fields='\n'.join(re.search(r'uint8_t '+name+r'\s*=.*?;',header).group() for name in ('refreshAction','refreshFrequency','textAntiAliasing'))
    code=PREAMBLE+enums+'\n'+fields+'\n'+CLASS_END
    for signature in ('uint8_t CrossPointSettings::defaultRefreshAction()', 'bool CrossPointSettings::supportsUc8279MagicFlash() const', 'bool CrossPointSettings::supportsMagicFlash() const', 'bool CrossPointSettings::isMagicFlash() const', 'bool CrossPointSettings::isTextAntiAliasingEnabled() const', 'uint8_t CrossPointSettings::getRefreshFrequencySetting() const','int CrossPointSettings::getRefreshFrequency() const'):
        code+=function(cpp,signature)+'\n'
    # Compile the actual initialization and generic numeric-loading statements;
    # unrelated string/font parsers are outside this targeted host fixture.
    prefix=cpp.split('bool CrossPointSettings::fromJson(JsonVariantConst doc) {',1)[1].split('  const int storedDateSynced',1)[0]
    json_body=cpp.split('bool CrossPointSettings::fromJson(JsonVariantConst doc) {',1)[1]
    clamp=json_body[json_body.index('  auto clamp ='):json_body.index('  auto visit =')]
    numeric=cpp.split('      const uint8_t fieldDefault =',1)[1].split('\n    }\n  };',1)[0]
    code+='bool CrossPointSettings::fromJson(JsonVariantConst doc) {\n'+prefix+clamp+'\n auto visit = [&](const SettingInfo& info) { const uint8_t fieldDefault ='+numeric+'\n };\nforEachBaseSetting(visit);return true;\n}\n'
    load=function(persist,'bool loadFromFile()').replace('bool loadFromFile()','bool CrossPointSettings::loadFromFile()',1)
    code+='using T=CrossPointSettings;\n'+load+'\n'
    boot=main[main.index('  const bool settingsLoaded = SETTINGS.loadFromFile();'):main.index('  // Push the saved timezone')]
    code+='void bootSettings() {\n'+boot+'\n}\n'
    code+=function(utils,'inline bool needsPeriodicReinforcement(')+'\n'+MAIN
    output.mkdir(parents=True,exist_ok=True)
    source=output/'magic-defaults.cpp';source.write_text(code,encoding='utf-8')
    program=output/'magic-defaults'
    subprocess.run(['g++','-std=c++17','-pthread','-I'+str(ROOT/'src'),'-I'+str(ROOT/'.pio/libdeps/tiny/ArduinoJson/src'),str(source),'-o',str(program)],check=True)
    result=subprocess.run([str(program)],capture_output=True,text=True,check=True)
    (output/'result.txt').write_text(result.stdout)
    print(result.stdout,end='')

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,required=True)
    run(parser.parse_args().output)
