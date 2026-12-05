#include "FrontlightButtonChord.h"

#include <cassert>
#include <cstdint>
#include <iostream>

using Chord = FrontlightButtonChord;
using Buttons = Chord::Buttons;
constexpr auto up = Chord::Up;
constexpr auto down = Chord::Down;
constexpr auto both = Chord::Both;

static void equals(Buttons observed, Buttons expected) {
  assert(observed.held == expected.held);
  assert(observed.pressed == expected.pressed);
  assert(observed.released == expected.released);
  assert(observed.toggle == expected.toggle);
}

int main() {
  // For either first contact, skewed chords have no single-button edges.
  for (const auto first : {up, down}) {
    const auto second = static_cast<uint8_t>(both ^ first);
    Chord chord;
    equals(chord.update(1, {} , true), {});
    equals(chord.update(10, {first, first, 0}, true), {});
    equals(chord.update(35, {both, second, 0}, true), {0, 0, 0, true});
    equals(chord.update(650, {both, 0, 0}, true), {});
    equals(chord.update(660, {second, 0, first}, true), {});
    equals(chord.update(670, {both, first, 0}, true), {});
    equals(chord.update(675, {first, 0, second}, true), {});
    equals(chord.update(690, {0, 0, first}, true), {});
    equals(chord.update(700, {both, both, 0}, true), {0, 0, 0, true});

    // A quick tap keeps its original release timing and supplies the press
    // required by page-turn-on-press configurations in the same frame.
    Chord tap;
    equals(tap.update(100, {first, first, 0}, true), {});
    equals(tap.update(130, {0, 0, first}, true), {0, first, first});
    equals(tap.update(134, {}, true), {});

    // A hold supplies a press after the window, and preserves held/release
    // samples at and beyond the reader's existing long-press threshold.
    Chord hold;
    equals(hold.update(100, {first, first, 0}, true), {});
    equals(hold.update(159, {first, 0, 0}, true), {});
    equals(hold.update(160, {first, 0, 0}, true), {first, first, 0});
    equals(hold.update(900, {first, 0, 0}, true), {first, 0, 0});
    equals(hold.update(930, {both, second, 0}, true), {both, second, 0});
    equals(hold.update(950, {first, 0, second}, true), {first, 0, second});
    equals(hold.update(970, {0, 0, first}, true), {0, 0, first});

    // A release plus a new opposite press in one hardware poll is not a chord.
    Chord adjacent;
    equals(adjacent.update(100, {first, first, 0}, true), {});
    equals(adjacent.update(125, {second, second, first}, true), {0, first, first});
    equals(adjacent.update(135, {0, 0, second}, true), {0, second, second});

    Chord expired;
    equals(expired.update(100, {first, first, 0}, true), {});
    equals(expired.update(160, {both, second, 0}, true), {both, both, 0});

    Chord rejected;
    equals(rejected.update(100, {first, first, 0}, true), {});
    equals(rejected.update(125, {both, second, 0}, false), {both, both, 0});
    equals(rejected.update(140, {both, 0, 0}, true), {both, 0, 0});

    Chord disabled;
    equals(disabled.update(100, {first, first, 0}, false), {first, first, 0});
    equals(disabled.update(105, {both, second, 0}, true), {both, second, 0});
  }
  Chord wraparound;
  equals(wraparound.update(UINT32_MAX - 10, {up, up, 0}, true), {});
  equals(wraparound.update(10, {both, down, 0}, true), {0, 0, 0, true});
  Chord wake;
  equals(wake.update(100, {both, 0, 0}, true), {both, 0, 0});
  equals(wake.update(105, {0, 0, both}, true), {0, 0, both});
  std::cout << "All frontlight chord input sequences passed.\n";
}
