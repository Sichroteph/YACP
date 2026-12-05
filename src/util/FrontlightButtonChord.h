#pragma once

#include <cstdint>

class FrontlightButtonChord {
 public:
  static constexpr uint8_t Up = 1u << 4;
  static constexpr uint8_t Down = 1u << 5;
  static constexpr uint8_t Both = Up | Down;
  static constexpr uint32_t PairWindowMs = 60;

  struct Buttons {
    uint8_t held;
    uint8_t pressed;
    uint8_t released;
    bool toggle = false;
  };

  Buttons update(uint32_t now, Buttons physical, bool allowChord) {
    if (phase == Phase::Chord) {
      // Keep both contacts consumed until they are both up, including the final release.
      if (physical.held == 0) phase = Phase::Idle;
      return {};
    }
    if (phase == Phase::Single) {
      if (physical.held == 0) phase = Phase::Idle;
      return physical;
    }
    if (phase == Phase::Pending) {
      const bool withinWindow = now - firstPressAt < PairWindowMs;
      if (allowChord && withinWindow && physical.held == Both) return startChord();
      if (allowChord && withinWindow && physical.held == firstButton) return {};
      if (allowChord && (physical.released & firstButton) && physical.held == (Both ^ firstButton)) {
        const auto finishedButton = firstButton;
        firstButton = physical.held;
        firstPressAt = now;
        return {0, finishedButton, finishedButton};
      }

      // Preserve the initial press for a single button. Its hardware hold timer
      // was never reset, so existing release and long-press behavior can run.
      physical.pressed |= firstButton;
      phase = physical.held == 0 ? Phase::Idle : Phase::Single;
      return physical;
    }
    if (!allowChord || physical.pressed == 0) {
      if (physical.held != 0) phase = Phase::Single;
      return physical;
    }
    if (physical.held == Both && physical.pressed == Both) return startChord();
    if (physical.held == Up || physical.held == Down) {
      firstButton = physical.held;
      firstPressAt = now;
      phase = Phase::Pending;
      return {};
    }
    return physical;
  }

 private:
  enum class Phase : uint8_t { Idle, Pending, Single, Chord };
  Phase phase = Phase::Idle;
  uint8_t firstButton = 0;
  uint32_t firstPressAt = 0;

  Buttons startChord() {
    phase = Phase::Chord;
    return {0, 0, 0, true};
  }
};
