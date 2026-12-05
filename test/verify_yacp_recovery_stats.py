"""Run the actual boot recovery merge helpers against independent binary vectors."""
import os, random, struct, subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
Q = ROOT / "qa-artifacts/beta4-recovery-20261128/stats-vectors"

def unix(p):
    p = p.resolve().as_posix()
    return "/mnt/" + p[0].lower() + p[2:]

def main():
    Q.mkdir(parents=True, exist_ok=True)
    source = Q / "runner.cpp"
    source.write_text(r"""#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
namespace legacy {
uint16_t u16(const uint8_t* p) { return p[0] | uint16_t(p[1]) << 8; }
uint32_t u32(const uint8_t* p) { return u16(p) | uint32_t(u16(p + 2)) << 16; }
void put16(uint8_t* p, uint16_t n) { p[0] = n; p[1] = n >> 8; }
void put32(uint8_t* p, uint32_t n) { put16(p, n); put16(p + 2, n >> 16); }
}
#include "src/util/LegacyRecoveryStats.h"
int main(int argc, char** argv) {
  std::ifstream input(argv[1], std::ios::binary);
  std::ofstream output(argv[2], std::ios::binary);
  uint8_t a[159], b[159], d[1469], e[1469];
  while (input.read(reinterpret_cast<char*>(a), sizeof(a))) {
    if (!input.read(reinterpret_cast<char*>(b), sizeof(b)) ||
        !input.read(reinterpret_cast<char*>(d), sizeof(d)) ||
        !input.read(reinterpret_cast<char*>(e), sizeof(e))) return 2;
    if (!legacy::recoveryGlobal(a, 159) || !legacy::recoveryGlobal(b, 159) ||
        !legacy::recoveryDaily(d, 1469) || !legacy::recoveryDaily(e, 1469)) return 3;
    legacy::recoveryMergeGlobal(a, b); legacy::recoveryMergeDaily(d, e);
    output.write(reinterpret_cast<char*>(a), sizeof(a));
    output.write(reinterpret_cast<char*>(d), sizeof(d));
  }
}
""", encoding="utf-8")
    rng = random.Random(181788)
    input_data, expected = bytearray(), bytearray()
    for case in range(256):
        anchors = [rng.choice([0, 1, 500, 9500, 10230, 60000, 2**32-1]) for _ in range(2)]
        globals_, daily_, counters, bits, minutes = [], [], [], [], []
        for day in anchors:
            g = bytearray(159); g[0] = 3
            c = [rng.choice([0, 1, 123, 36000, 2**32-1]) for _ in range(15)]
            for i, value in enumerate(c): struct.pack_into("<I", g, 1+4*i, value)
            struct.pack_into("<I", g, 61, day)
            flags = [rng.choice([False, True]) for _ in range(730)]
            for i, flag in enumerate(flags):
                if flag: g[65+i//8] |= 1 << (i%8)
            struct.pack_into("<H", g, 157, case)
            values = [rng.choice([0, 1, 600, 1440]) for _ in range(730)]
            d = b"CRHM\2" + struct.pack("<I730H", day, *values)
            globals_.append(g); daily_.append(d); counters.append(c); bits.append(flags); minutes.append(values)
        input_data += globals_[0]+globals_[1]+daily_[0]+daily_[1]
        day = max(anchors); g = bytearray(159); g[0] = 3
        for i in range(15): struct.pack_into("<I", g, 1+4*i, min(2**32-1, counters[0][i]+counters[1][i]))
        struct.pack_into("<I", g, 61, day)
        values = []
        for i in range(730):
            flag = False; value = 0
            for side in range(2):
                index = i-(day-anchors[side])
                if 0 <= index < 730: flag |= bits[side][index]; value += minutes[side][index]
            if flag: g[65+i//8] |= 1 << (i%8)
            values.append(min(1440, value))
        struct.pack_into("<H", g, 157, case)
        expected += g + b"CRHM\2" + struct.pack("<I730H", day, *values)
    (Q/"input.bin").write_bytes(input_data)
    subprocess.run(["wsl", "-d", "YACP-Simulator", "--", "g++", "-std=c++17", "-Wall", "-Wextra", "-I"+unix(ROOT), unix(source), "-o", unix(Q/"runner")], check=True)
    subprocess.run(["wsl", "-d", "YACP-Simulator", "--", unix(Q/"runner"), unix(Q/"input.bin"), unix(Q/"output.bin")], check=True)
    assert (Q/"output.bin").read_bytes() == expected
    print("256 actual C++ recovery history vectors passed (alignment, saturation, distant dates).")

if __name__ == "__main__": main()
