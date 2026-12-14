// Motion core shared by main.cpp (hardware, profile runner) and cloud_client.cpp.
#pragma once

#include <Arduino.h>
#include <AccelStepper.h>

extern AccelStepper stepper;
extern bool calibrated;

long cmToMicrosteps(float distanceCm);      // clamped to the rail's travel limits
float microstepsToCm(long microsteps);
float applySpeedCmPerSec(float requestedCmPerSec);   // clamped to the speed ceiling; <=0 = ceiling

// ---- hybrid approach profile: fast sweep, small slow steps with a dwell, return home ----
struct Profile {
  float fastEndCm;   // fast sweep ends here (40 -> fastEndCm)
  float targetCm;    // slow steps continue until here
  float stepCm;      // slow step size
  float fastCmS;
  float slowCmS;
  uint32_t dwellMs;  // pause at every stop (the tracker reads the eye here)
  bool continuousSweep; // alternate continuously between targetCm and fastEndCm
};

bool profileStart(const Profile &p);        // false if rejected (bad numbers)
void profileAbort();
bool profileActive();                       // running (not held)
// Hold: decelerate and stand still but REMEMBER the profile, so profileResume() continues it
// from the same leg/step/dwell. Used for a lost link. Any stop, disarm or new command cancels it.
bool profilePause(const char *reason);      // true if a running profile is now held
bool profileHeld();
unsigned long profileHeldMs();              // how long it has been held
bool profileResume();
bool profileFinished();                    // true once, after a profile ran to completion
const char *profileStateName();

// Stop moving as soon as possible (decelerates), cancel any profile, remember why.
void railHardStop(const char *reason);
const char *railStopReason();
void railClearStopReason();

// ---- cloud relay client (cloud_client.cpp); no-ops unless RAIL_MODE_CLOUD ----
// Returns true if WiFi joined and cloud mode is active; false if caller should
// fall back to local AP / WiFi setup mode.
bool cloudBegin(const char *ssid, const char *password, const char *railId, const char *railSecret);
void cloudTick();
