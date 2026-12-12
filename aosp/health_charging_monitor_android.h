// SPDX-FileCopyrightText: The halogenOS Project
// SPDX-License-Identifier: Apache-2.0

#ifndef UPDATE_ENGINE_AOSP_HEALTH_CHARGING_MONITOR_ANDROID_H_
#define UPDATE_ENGINE_AOSP_HEALTH_CHARGING_MONITOR_ANDROID_H_

#include <memory>
#include <optional>

#include <android-base/macros.h>

namespace chromeos_update_engine {

class HealthChargingMonitor {
 public:
  HealthChargingMonitor();
  ~HealthChargingMonitor();

  std::optional<bool> QueryChargingState();
  bool RegisterCallback(bool initial_charging, int wake_fd);
  void UnregisterCallback();
  bool LatestChargingState() const;
  bool HasDied() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  DISALLOW_COPY_AND_ASSIGN(HealthChargingMonitor);
};

}  // namespace chromeos_update_engine

#endif  // UPDATE_ENGINE_AOSP_HEALTH_CHARGING_MONITOR_ANDROID_H_
