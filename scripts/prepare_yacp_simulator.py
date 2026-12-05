"""Apply YACP compatibility fixes to the pinned simulator dependency."""

from pathlib import Path
import sys

Import("env")

root = Path(env["PROJECT_DIR"]).resolve()
sys.path.insert(0, str(root / "scripts"))
from patch_yacp_simulator_storage import patch as patch_storage

simulator_src = Path(env.subst("$PROJECT_LIBDEPS_DIR")) / env["PIOENV"] / "simulator" / "src"
patch_storage(simulator_src / "HalStorage.cpp")

storage = simulator_src / "HalStorage.cpp"
text = storage.read_text(encoding="utf-8")
if "#include <ReadingDataPath.h>" not in text:
    text = text.replace('#include "HalStorage.h"', '#include "HalStorage.h"\n#include <ReadingDataPath.h>', 1)
    anchor = "std::string resolveStoragePath(const char *path) {"
    if text.count(anchor) != 1:
        raise ValueError("Unknown simulator storage path resolver")
    text = text.replace(anchor, anchor + "\n  path = reading_data::resolve(path);", 1)
    storage.write_text(text, encoding="utf-8")

# Host rendering cannot exercise the retained physical display wake path.
gpio = simulator_src / "HalGPIO.h"
text = gpio.read_text(encoding="utf-8")
if "supportsReaderWakePreview()" not in text:
    anchor = "public:"
    if anchor not in text:
        raise ValueError("Unknown simulator GPIO interface")
    text = text.replace(anchor, anchor + "\n  bool supportsReaderWakePreview() const { return false; }", 1)
    gpio.write_text(text, encoding="utf-8")
if "samplePhysicalSideButtons()" not in text:
    text = text.replace("public:", "public:\n  uint8_t samplePhysicalSideButtons() { return 0; }", 1)
    gpio.write_text(text, encoding="utf-8")

# RC03 introduced input-style routing and the reader-refresh scope. The pinned
# host model supports the Xteink profiles, not OnePage or physical panel LUTs.
board = simulator_src / "BoardConfig.h"
text = board.read_text(encoding="utf-8")
if "enum class InputStyle" not in text:
    sdk_board = (root / "freeink-sdk/libs/hardware/BoardConfig/include/BoardConfig.h").read_text(encoding="utf-8")
    start = sdk_board.index("enum class InputStyle : uint8_t {")
    end = sdk_board.index("};", start) + 2
    anchor = "struct BoardProfile {"
    if text.count(anchor) != 1:
        raise ValueError("Unknown pinned simulator board profile layout")
    text = text.replace(anchor, sdk_board[start:end] + "\n\n" + anchor, 1)
# Append at the end so existing aggregate board initializers keep their slots.
field = "  InputStyle inputStyle = FREEINK_MCU_C3 ? InputStyle::XteinkAdcLadder : InputStyle::DigitalButtons;"
text = text.replace("\n" + field, "", 1)
profile_end = text.index("\n};", text.index("struct BoardProfile {"))
text = text[:profile_end] + "\n" + field + text[profile_end:]
if "bool isOnePage()" not in text:
    anchor = "inline bool isX4Pro()"
    if text.count(anchor) != 1:
        raise ValueError("Unknown pinned simulator board helpers")
    text = text.replace(anchor, "inline bool isOnePage() { return false; }\n" + anchor, 1)
board.write_text(text, encoding="utf-8")

display = simulator_src / "HalDisplay.h"
text = display.read_text(encoding="utf-8")
if "setReaderRefresh(" not in text:
    anchor = "public:"
    if text.count(anchor) != 1:
        raise ValueError("Unknown pinned simulator display interface")
    text = text.replace(anchor, anchor + "\n  // Physical panel refresh waveforms are outside the host model.\n  void setReaderRefresh(bool) {}", 1)
    display.write_text(text, encoding="utf-8")

# Physical controller power/tone modes do not alter host pixel storage.
text = display.read_text(encoding="utf-8")
for signature, method in (
    ("controllerIdle(", "  void controllerIdle() {}"),
    ("setOverlayFullTone(", "  void setOverlayFullTone(bool) {}"),
    ("controllerName(", '  const char* controllerName() const { return "Simulator"; }'),
    ("displayRetainedGrayscaleOverlay(", "  bool displayRetainedGrayscaleOverlay(uint16_t, uint16_t, uint16_t, uint16_t, bool) { return false; }"),
):
    if signature not in text:
        text = text.replace("public:", "public:\n" + method, 1)
display.write_text(text, encoding="utf-8")

# Host directories have no physical SD card capacity. Report unavailable rather
# than inventing a capacity or scanning the PC's disk from the About screen.
storage_header = simulator_src / "HalStorage.h"
text = storage_header.read_text(encoding="utf-8")
if "sdTotalBytes(" not in text:
    text = text.replace("public:", "public:\n  uint64_t sdTotalBytes() { return 0; }\n  bool sdUsedBytes(uint64_t&) { return false; }", 1)
    storage_header.write_text(text, encoding="utf-8")

text = board.read_text(encoding="utf-8")
if "Tma525c" not in text:
    start = text.index("enum class TouchController : uint8_t {")
    end = text.index("}", start)
    comma = "" if text[:end].rstrip().endswith(",") else ","
    text = text[:end].rstrip() + comma + " Tma525c " + text[end:]
    board.write_text(text, encoding="utf-8")

text = gpio.read_text(encoding="utf-8")
if "isPowerButtonPhysicallyPressed(" not in text:
    text = text.replace("public:", "public:\n  bool isPowerButtonPhysicallyPressed() const { return isPressed(BTN_POWER); }", 1)
    gpio.write_text(text, encoding="utf-8")
power_header = simulator_src / "HalPowerManager.h"
text = power_header.read_text(encoding="utf-8")
if "readBatteryPercentage(" not in text:
    text = text.replace("public:", "public:\n  bool readBatteryPercentage(uint16_t& value) const { value = getBatteryPercentage(); return true; }", 1)
    power_header.write_text(text, encoding="utf-8")

# The pinned native HTTP transport stores response fields in a map. Its
# single collected value is the host limitation; real repeated-field behavior
# is covered separately against the production SDK HTTP parser.
secure_http = simulator_src / "SecureHttpClient.h"
text = secure_http.read_text(encoding="utf-8")
if "getCombinedHeader(" not in text:
    anchor = "  static bool tls13Available()"
    if text.count(anchor) != 1:
        raise ValueError("Unknown pinned simulator secure HTTP interface")
    method = "  std::string getCombinedHeader(const char* name) const { return http_.getHeader(name); }\n\n"
    text = text.replace(anchor, method + anchor, 1)
    secure_http.write_text(text, encoding="utf-8")

freertos = simulator_src / "freertos/FreeRTOS.h"
text = freertos.read_text(encoding="utf-8")
if "#define pdPASS" not in text:
    text += "\n#define pdPASS pdTRUE\n"
    freertos.write_text(text, encoding="utf-8")

# The device's verified OTA metadata client configures this ESP-IDF field.
# The host shim should honor it for both GET entry points.
http_client = simulator_src / "esp_http_client.h"
text = http_client.read_text(encoding="utf-8")
field = "  bool disable_auto_redirect = false;"
old_call = "          response, true, timeouts(handle->config)))"
new_call = "          response, !handle->config.disable_auto_redirect, timeouts(handle->config)))"
if field not in text:
    anchor = "  bool keep_alive_enable = false;"
    if text.count(anchor) != 1 or text.count(old_call) != 2:
        raise ValueError("Unknown pinned simulator HTTP client layout")
    text = text.replace(anchor, anchor + "\n" + field).replace(old_call, new_call)
    http_client.write_text(text, encoding="utf-8")
elif text.count(new_call) != 2:
    raise ValueError("Simulator HTTP client contains an incomplete compatibility patch")


# YACP provides its production discovery code for stable/beta fixtures. Keep
# the pinned simulator's non-destructive installation stub.
ota = simulator_src / "simulator_ota.cpp"
text = ota.read_text(encoding="utf-8")
start = "bool OtaUpdater::isUpdateNewer()"
end = "#ifdef CROSSINK_VERSION\nOtaUpdater::OtaUpdaterError"
if start in text:
    begin = text.index(start)
    finish = text.index(end, begin)
    ota.write_text(text[:begin] + text[finish:], encoding="utf-8")

from patch_yacp_simulator_network import patch as patch_network
patch_network(simulator_src, root)
