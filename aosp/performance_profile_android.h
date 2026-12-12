// SPDX-FileCopyrightText: The halogenOS Project
// SPDX-License-Identifier: Apache-2.0

#ifndef UPDATE_ENGINE_AOSP_PERFORMANCE_PROFILE_ANDROID_H_
#define UPDATE_ENGINE_AOSP_PERFORMANCE_PROFILE_ANDROID_H_

#include <sys/types.h>

#include <functional>
#include <memory>

#include <android-base/macros.h>

namespace chromeos_update_engine {

class PerformanceProfileController {
 public:
  PerformanceProfileController();
  ~PerformanceProfileController();

  void Start(std::function<pid_t()> get_postinstall_pid);
  void Stop();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  DISALLOW_COPY_AND_ASSIGN(PerformanceProfileController);
};

}  // namespace chromeos_update_engine

#endif  // UPDATE_ENGINE_AOSP_PERFORMANCE_PROFILE_ANDROID_H_
