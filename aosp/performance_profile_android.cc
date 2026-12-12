// SPDX-FileCopyrightText: The halogenOS Project
// SPDX-License-Identifier: Apache-2.0

#include "update_engine/aosp/performance_profile_android.h"

#include <errno.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <cstdint>
#include <string_view>
#include <utility>

#include <android-base/unique_fd.h>
#include <base/bind.h>
#include <base/files/file_descriptor_watcher_posix.h>
#include <base/logging.h>
#include <base/message_loop/message_loop_current.h>
#include <base/posix/eintr_wrapper.h>
#include <brillo/message_loops/message_loop.h>
#include <processgroup/processgroup.h>

#include "update_engine/aosp/health_charging_monitor_android.h"

namespace chromeos_update_engine {

namespace {

constexpr std::string_view kBoostProfile = "CPUSET_SP_FOREGROUND";
constexpr std::string_view kDefaultProfile = "OtaProfiles";

std::string_view ProfileName(bool boost) {
  return boost ? kBoostProfile : kDefaultProfile;
}

bool ApplyProfileToProcess(pid_t pid, bool boost) {
  return SetProcessProfiles(0, pid, {ProfileName(boost)});
}

void ApplyProfileToPostinstall(pid_t pid, bool boost) {
  if (pid > 0 && !ApplyProfileToProcess(pid, boost)) {
    LOG(WARNING) << "Failed to apply " << ProfileName(boost)
                 << " profile to postinstall pid " << pid;
  }
}

}  // namespace

struct PerformanceProfileController::Impl {
  void SetupCallback(bool initial_charging);
  void TeardownCallback();
  void OnChargingSignal();
  void ApplyProfiles(bool boost);

  HealthChargingMonitor health_monitor;
  android::base::unique_fd wake_fd;
  std::unique_ptr<base::FileDescriptorWatcher::Controller> wake_watcher;
  std::function<pid_t()> get_postinstall_pid;
  bool active{false};
  bool boosted{false};
  bool callback_registered{false};
};

PerformanceProfileController::PerformanceProfileController()
    : impl_(std::make_unique<Impl>()) {}

PerformanceProfileController::~PerformanceProfileController() {
  Stop();
}

void PerformanceProfileController::Start(
    std::function<pid_t()> get_postinstall_pid) {
  impl_->get_postinstall_pid = std::move(get_postinstall_pid);
  impl_->active = true;

  const bool initial_charging =
      impl_->health_monitor.QueryChargingState().value_or(false);
  if (impl_->callback_registered && impl_->health_monitor.HasDied()) {
    impl_->TeardownCallback();
  }
  if (!impl_->callback_registered) {
    impl_->SetupCallback(initial_charging);
  }
  if (!impl_->callback_registered) {
    if (impl_->boosted) {
      impl_->ApplyProfiles(/*boost=*/false);
    }
    if (initial_charging) {
      LOG(WARNING) << "Skipping performance profile boost without Health HAL "
                      "callback";
    }
    return;
  }
  impl_->ApplyProfiles(initial_charging);
}

void PerformanceProfileController::Stop() {
  const pid_t postinstall_pid =
      impl_->get_postinstall_pid ? impl_->get_postinstall_pid() : 0;
  impl_->active = false;
  impl_->get_postinstall_pid = nullptr;
  impl_->TeardownCallback();

  if (impl_->boosted) {
    if (!ApplyProfileToProcess(getpid(), /*boost=*/false)) {
      LOG(WARNING) << "Failed to restore " << kDefaultProfile
                   << " for update_engine";
    }
    ApplyProfileToPostinstall(postinstall_pid, /*boost=*/false);
    impl_->boosted = false;
    LOG(INFO) << "Restored update_engine performance profile to "
              << kDefaultProfile;
  }
}

void PerformanceProfileController::Impl::SetupCallback(bool initial_charging) {
  if (!base::MessageLoopCurrentForIO::IsSet() ||
      !brillo::MessageLoop::ThreadHasCurrent()) {
    return;
  }

  wake_fd.reset(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
  if (wake_fd.get() < 0) {
    PLOG(WARNING) << "Failed to create eventfd for charging state signals";
    return;
  }

  wake_watcher = base::FileDescriptorWatcher::WatchReadable(
      wake_fd.get(),
      base::BindRepeating(&PerformanceProfileController::Impl::OnChargingSignal,
                          base::Unretained(this)));

  if (!health_monitor.RegisterCallback(initial_charging, wake_fd.get())) {
    TeardownCallback();
    return;
  }
  callback_registered = true;
}

void PerformanceProfileController::Impl::TeardownCallback() {
  health_monitor.UnregisterCallback();
  callback_registered = false;
  wake_watcher.reset();
  wake_fd.reset();
}

void PerformanceProfileController::Impl::OnChargingSignal() {
  if (wake_fd.get() >= 0) {
    uint64_t count = 0;
    const ssize_t bytes_read =
        HANDLE_EINTR(read(wake_fd.get(), &count, sizeof(count)));
    if (bytes_read < 0 && errno != EAGAIN) {
      PLOG(WARNING) << "Failed to drain charging state wake fd";
    }
  }
  if (!active || !callback_registered) {
    return;
  }

  if (health_monitor.HasDied()) {
    LOG(WARNING) << "Health HAL died; restoring " << kDefaultProfile
                 << " and stopping charging monitor";
    if (boosted) {
      ApplyProfiles(/*boost=*/false);
    }
    TeardownCallback();
    return;
  }

  const bool charging = health_monitor.LatestChargingState();
  if (charging != boosted) {
    ApplyProfiles(charging);
  }
}

void PerformanceProfileController::Impl::ApplyProfiles(bool boost) {
  const bool state_changed = (boost != boosted);
  if (!ApplyProfileToProcess(getpid(), boost)) {
    LOG(WARNING) << "Failed to apply " << ProfileName(boost)
                 << " profile to update_engine";
  }
  boosted = boost;
  if (state_changed) {
    LOG(INFO)
        << (boost
                ? "Device is charging; boosted update_engine performance profile"
                : "Restored update_engine performance profile to OtaProfiles");
  }

  const pid_t postinstall_pid =
      get_postinstall_pid ? get_postinstall_pid() : 0;
  ApplyProfileToPostinstall(postinstall_pid, boost);
}

}  // namespace chromeos_update_engine
