// SPDX-FileCopyrightText: The halogenOS Project
// SPDX-License-Identifier: Apache-2.0

#include "update_engine/aosp/health_charging_monitor_android.h"

#include <errno.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <aidl/android/hardware/health/BatteryStatus.h>
#include <aidl/android/hardware/health/BnHealthInfoCallback.h>
#include <aidl/android/hardware/health/HealthInfo.h>
#include <aidl/android/hardware/health/IHealth.h>
#include <aidl/android/hardware/health/IHealthInfoCallback.h>
#include <android-base/logging.h>
#include <android/binder_auto_utils.h>
#include <android/binder_ibinder.h>
#include <android/binder_interface_utils.h>
#include <android/binder_manager.h>
#include <android/hidl/base/1.0/IBase.h>
#include <health-shim/shim.h>
#include <healthhalutils/HealthHalUtils.h>
#include <hidl/HidlSupport.h>
#include <hwbinder/ProcessState.h>
#include <utils/StrongPointer.h>

namespace chromeos_update_engine {

namespace {

using AidlHealth = aidl::android::hardware::health::IHealth;
using HidlHealth = android::hardware::health::V2_0::IHealth;

struct HealthService {
  std::shared_ptr<AidlHealth> aidl;
  android::sp<HidlHealth> hidl;

  explicit operator bool() const { return aidl != nullptr; }
  void Reset() {
    aidl.reset();
    hidl.clear();
  }
};

struct SharedSignal {
  std::atomic<bool> charging{false};
  std::atomic<bool> hal_died{false};
  std::mutex wake_mu;
  int wake_fd{-1};

  void Wake() {
    std::lock_guard<std::mutex> lock(wake_mu);
    if (wake_fd >= 0) {
      const uint64_t one = 1;
      const ssize_t written =
          TEMP_FAILURE_RETRY(write(wake_fd, &one, sizeof(one)));
      if (written < 0 && errno != EAGAIN) {
        PLOG(WARNING) << "Failed to signal charging state change";
      }
    }
  }

  void SignalDeath() {
    charging.store(false, std::memory_order_release);
    hal_died.store(true, std::memory_order_release);
    Wake();
  }

  void DisarmWake() {
    std::lock_guard<std::mutex> lock(wake_mu);
    wake_fd = -1;
  }
};

bool IsChargingInfo(const aidl::android::hardware::health::HealthInfo& info) {
  return info.chargerAcOnline || info.chargerUsbOnline ||
         info.chargerWirelessOnline || info.chargerDockOnline ||
         info.batteryStatus ==
             aidl::android::hardware::health::BatteryStatus::CHARGING;
}

void EnsureHwBinderThreadPoolStarted() {
  static std::once_flag started;
  std::call_once(started, []() {
    const android::status_t status =
        android::hardware::ProcessState::self()->setThreadPoolConfiguration(
            1, /*callerJoinsPool=*/false);
    if (status != android::OK) {
      LOG(WARNING) << "Failed to configure hwbinder threadpool: " << status;
    }
    android::hardware::ProcessState::self()->startThreadPool();
  });
}

HealthService AcquireHealthService() {
  using aidl::android::hardware::health::HealthShim;

  const std::string service_name =
      std::string(AidlHealth::descriptor) + "/default";
  if (AServiceManager_isDeclared(service_name.c_str())) {
    ndk::SpAIBinder binder(AServiceManager_checkService(service_name.c_str()));
    if (binder.get() != nullptr) {
      if (auto aidl = AidlHealth::fromBinder(binder); aidl != nullptr) {
        return {.aidl = std::move(aidl), .hidl = nullptr};
      }
    }
  }

  android::sp<HidlHealth> hidl_health =
      android::hardware::health::V2_0::get_health_service();
  if (hidl_health != nullptr) {
    // AIDL callbacks on /dev/binder are dispatched by BinderWatcher on the
    // single-threaded main loop; legacy HIDL uses /dev/hwbinder separately.
    EnsureHwBinderThreadPoolStarted();
    return {.aidl = ndk::SharedRefBase::make<HealthShim>(hidl_health),
            .hidl = std::move(hidl_health)};
  }
  return {};
}

void OnAidlHealthBinderDied(void* cookie) {
  auto* weak_signal = static_cast<std::weak_ptr<SharedSignal>*>(cookie);
  if (auto signal = weak_signal->lock()) {
    signal->SignalDeath();
  }
}

void OnAidlHealthBinderUnlinked(void* cookie) {
  delete static_cast<std::weak_ptr<SharedSignal>*>(cookie);
}

class HidlHealthDeathRecipient final
    : public android::hardware::hidl_death_recipient {
 public:
  explicit HidlHealthDeathRecipient(std::weak_ptr<SharedSignal> signal)
      : signal_(std::move(signal)) {}
  ~HidlHealthDeathRecipient() override = default;

  void serviceDied(
      uint64_t /*cookie*/,
      const android::wp<android::hidl::base::V1_0::IBase>& /*who*/) override {
    if (auto signal = signal_.lock()) {
      signal->SignalDeath();
    }
  }

 private:
  std::weak_ptr<SharedSignal> signal_;
};

class HealthCallback final
    : public aidl::android::hardware::health::BnHealthInfoCallback {
 public:
  explicit HealthCallback(std::shared_ptr<SharedSignal> signal)
      : signal_(std::move(signal)) {}
  ~HealthCallback() override = default;

  ndk::ScopedAStatus healthInfoChanged(
      const aidl::android::hardware::health::HealthInfo& info) override {
    signal_->charging.store(IsChargingInfo(info), std::memory_order_release);
    signal_->Wake();
    return ndk::ScopedAStatus::ok();
  }

 private:
  std::shared_ptr<SharedSignal> signal_;
};

}  // namespace

struct HealthChargingMonitor::Impl {
  bool LinkDeathRecipient(const std::shared_ptr<SharedSignal>& new_signal);
  void UnlinkDeathRecipient();

  HealthService health;
  std::shared_ptr<aidl::android::hardware::health::IHealthInfoCallback>
      callback;
  std::shared_ptr<SharedSignal> signal;
  ndk::ScopedAIBinder_DeathRecipient aidl_death_recipient;
  void* aidl_death_cookie{nullptr};
  android::sp<HidlHealthDeathRecipient> hidl_death_recipient;
};

bool HealthChargingMonitor::Impl::LinkDeathRecipient(
    const std::shared_ptr<SharedSignal>& new_signal) {
  if (health.hidl != nullptr) {
    auto recipient = android::sp<HidlHealthDeathRecipient>::make(new_signal);
    const android::hardware::Return<bool> link_ret =
        health.hidl->linkToDeath(recipient, /*cookie=*/0);
    if (!link_ret.isOk() || !link_ret) {
      if (!link_ret.isOk()) {
        health.Reset();
      }
      LOG(WARNING) << "Failed to link death recipient to HIDL Health HAL: "
                   << link_ret.description();
      return false;
    }
    hidl_death_recipient = std::move(recipient);
    return true;
  }

  ndk::SpAIBinder binder = health.aidl->asBinder();
  if (binder.get() == nullptr) {
    health.Reset();
    LOG(WARNING) << "AIDL Health HAL binder is null";
    return false;
  }

  ndk::ScopedAIBinder_DeathRecipient recipient(
      AIBinder_DeathRecipient_new(&OnAidlHealthBinderDied));
  if (recipient.get() == nullptr) {
    LOG(WARNING) << "Failed to create AIDL Health HAL death recipient";
    return false;
  }
  AIBinder_DeathRecipient_setOnUnlinked(recipient.get(),
                                        &OnAidlHealthBinderUnlinked);

  // Ownership of raw_cookie transfers to AIBinder_linkToDeath, which guarantees
  // OnAidlHealthBinderUnlinked runs once even on link failure.
  auto cookie = std::make_unique<std::weak_ptr<SharedSignal>>(new_signal);
  void* raw_cookie = cookie.release();
  const binder_status_t link_status =
      AIBinder_linkToDeath(binder.get(), recipient.get(), raw_cookie);
  if (link_status != STATUS_OK) {
    if (link_status == STATUS_DEAD_OBJECT) {
      health.Reset();
    }
    LOG(WARNING) << "Failed to link death recipient to AIDL Health HAL: "
                 << link_status;
    return false;
  }

  aidl_death_recipient = std::move(recipient);
  aidl_death_cookie = raw_cookie;
  return true;
}

void HealthChargingMonitor::Impl::UnlinkDeathRecipient() {
  if (hidl_death_recipient != nullptr) {
    if (health.hidl != nullptr) {
      const android::hardware::Return<bool> unlink_ret =
          health.hidl->unlinkToDeath(hidl_death_recipient);
      if (!unlink_ret.isOk()) {
        LOG(WARNING)
            << "Failed to unlink death recipient from HIDL Health HAL: "
            << unlink_ret.description();
      }
    }
    hidl_death_recipient.clear();
  }
  if (aidl_death_recipient.get() != nullptr) {
    if (health.aidl != nullptr) {
      ndk::SpAIBinder binder = health.aidl->asBinder();
      if (binder.get() != nullptr) {
        AIBinder_unlinkToDeath(binder.get(), aidl_death_recipient.get(),
                               aidl_death_cookie);
      }
    }
    aidl_death_recipient.set(nullptr);
    aidl_death_cookie = nullptr;
  }
}

HealthChargingMonitor::HealthChargingMonitor()
    : impl_(std::make_unique<Impl>()) {}

HealthChargingMonitor::~HealthChargingMonitor() {
  UnregisterCallback();
}

std::optional<bool> HealthChargingMonitor::QueryChargingState() {
  if (!impl_->health) {
    impl_->health = AcquireHealthService();
  }
  if (!impl_->health) {
    return std::nullopt;
  }

  aidl::android::hardware::health::HealthInfo info;
  ndk::ScopedAStatus status = impl_->health.aidl->getHealthInfo(&info);
  if (status.getStatus() == STATUS_DEAD_OBJECT) {
    if (impl_->signal) {
      impl_->signal->SignalDeath();
    }
    if (!impl_->callback) {
      impl_->health = AcquireHealthService();
      if (!impl_->health) {
        return std::nullopt;
      }
      status = impl_->health.aidl->getHealthInfo(&info);
    }
  }
  if (!status.isOk()) {
    if (status.getStatus() == STATUS_DEAD_OBJECT && !impl_->callback) {
      impl_->health.Reset();
    }
    LOG(WARNING) << "Failed to query Health HAL for charging state: "
                 << status.getDescription();
    return std::nullopt;
  }

  return IsChargingInfo(info);
}

bool HealthChargingMonitor::RegisterCallback(bool initial_charging,
                                             int wake_fd) {
  if (impl_->callback || impl_->signal) {
    UnregisterCallback();
  }
  if (!impl_->health) {
    impl_->health = AcquireHealthService();
  }
  if (!impl_->health) {
    return false;
  }

  auto signal = std::make_shared<SharedSignal>();
  signal->charging.store(initial_charging, std::memory_order_release);
  signal->wake_fd = wake_fd;

  if (!impl_->LinkDeathRecipient(signal)) {
    signal->DisarmWake();
    return false;
  }

  auto callback = ndk::SharedRefBase::make<HealthCallback>(signal);
  ndk::ScopedAStatus status = impl_->health.aidl->registerCallback(callback);
  if (!status.isOk()) {
    impl_->UnlinkDeathRecipient();
    if (status.getExceptionCode() == EX_TRANSACTION_FAILED) {
      impl_->health.Reset();
    }
    LOG(WARNING) << "Failed to register Health HAL callback: "
                 << status.getDescription();
    signal->DisarmWake();
    return false;
  }

  impl_->signal = std::move(signal);
  impl_->callback = std::move(callback);
  return true;
}

void HealthChargingMonitor::UnregisterCallback() {
  const bool hal_died =
      impl_->signal && impl_->signal->hal_died.load(std::memory_order_acquire);
  if (hal_died) {
    impl_->aidl_death_recipient.set(nullptr);
    impl_->aidl_death_cookie = nullptr;
    impl_->hidl_death_recipient.clear();
    impl_->callback.reset();
    impl_->health.Reset();
  } else {
    impl_->UnlinkDeathRecipient();
    if (impl_->health.aidl && impl_->callback) {
      ndk::ScopedAStatus status =
          impl_->health.aidl->unregisterCallback(impl_->callback);
      if (!status.isOk()) {
        if (status.getExceptionCode() == EX_TRANSACTION_FAILED) {
          impl_->health.Reset();
        }
        LOG(WARNING) << "Failed to unregister Health HAL callback: "
                     << status.getDescription();
      }
    }
    impl_->callback.reset();
  }

  if (impl_->signal) {
    impl_->signal->DisarmWake();
  }
  impl_->signal.reset();
}

bool HealthChargingMonitor::LatestChargingState() const {
  if (!impl_->signal ||
      impl_->signal->hal_died.load(std::memory_order_acquire)) {
    return false;
  }
  return impl_->signal->charging.load(std::memory_order_acquire);
}

bool HealthChargingMonitor::HasDied() const {
  return impl_->signal ? impl_->signal->hal_died.load(std::memory_order_acquire)
                       : false;
}

}  // namespace chromeos_update_engine
