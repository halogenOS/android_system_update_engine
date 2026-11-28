//
// SPDX-FileCopyrightText: The halogenOS Project
// SPDX-License-Identifier: Apache-2.0
//

#include "update_engine/aosp/copy_radio_partitions_action.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <utility>

#include <android-base/properties.h>
#include <base/logging.h>
#include <base/strings/string_split.h>

#include "update_engine/common/constants.h"
#include "update_engine/common/error_code.h"
#include "update_engine/common/utils.h"
#include "update_engine/payload_consumer/delta_performer.h"

using android::base::unique_fd;

namespace chromeos_update_engine {

namespace {

constexpr char kAbRadioPartitionsProp[] = "ro.vendor.build.ab_radio_partitions";
constexpr char kBootCompletedProp[] = "sys.boot_completed";
constexpr char kBuildFingerprintProp[] = "ro.build.fingerprint";
constexpr char kVendorBuildFingerprintProp[] = "ro.vendor.build.fingerprint";
// The interval CleanupPreviousUpdateAction checks sys.boot_completed and
// IsSlotMarkedSuccessful with.
constexpr auto kBootStateCheckInterval = base::TimeDelta::FromSeconds(2);
// The size FilesystemVerifierAction reads per message loop task, which keeps
// the binder service responsive between chunks.
constexpr size_t kChunkSize = 128 * 1024;

std::vector<std::string> ListAbRadioPartitions() {
  return base::SplitString(
      android::base::GetProperty(kAbRadioPartitionsProp, ""),
      ",",
      base::TRIM_WHITESPACE,
      base::SPLIT_WANT_NONEMPTY);
}

unique_fd OpenBlockDevice(const std::string& path, int flags) {
  unique_fd fd(open(path.c_str(), flags | O_CLOEXEC));
  if (fd < 0) {
    PLOG(ERROR) << "Unable to open " << path;
  }
  return fd;
}

bool ReadChunk(int fd,
               std::vector<uint8_t>* chunk,
               size_t length,
               off64_t offset) {
  ssize_t bytes_read = 0;
  if (!utils::PReadAll(fd, chunk->data(), length, offset, &bytes_read) ||
      bytes_read != static_cast<ssize_t>(length)) {
    PLOG(ERROR) << "Unable to read " << length << " bytes at offset " << offset;
    return false;
  }
  return true;
}

}  // namespace

std::ostream& operator<<(std::ostream& out,
                         CopyRadioPartitionsAction::Outcome outcome) {
  switch (outcome) {
    case CopyRadioPartitionsAction::Outcome::kUnchanged:
      return out << "unchanged";
    case CopyRadioPartitionsAction::Outcome::kCopied:
      return out << "copied";
    case CopyRadioPartitionsAction::Outcome::kFailed:
      return out << "failed";
  }
}

CopyRadioPartitionsAction::CopyRadioPartitionsAction(
    PrefsInterface* prefs, BootControlInterface* boot_control)
    : prefs_(prefs),
      boot_control_(boot_control),
      current_slot_(boot_control->GetCurrentSlot()),
      other_slot_(current_slot_ == 0 ? 1 : 0) {}

void CopyRadioPartitionsAction::PerformAction() {
  partitions_ = ListAbRadioPartitions();
  partition_index_ = 0;
  all_succeeded_ = true;
  if (partitions_.empty() || boot_control_->GetNumSlots() < 2 ||
      current_slot_ >= 2) {
    processor_->ActionComplete(this, ErrorCode::kSuccess);
    return;
  }
  WaitBootCompletedOrSchedule();
}

void CopyRadioPartitionsAction::TerminateProcessing() {
  scheduled_task_.Cancel();
  copy_.reset();
}

void CopyRadioPartitionsAction::Schedule(std::function<void()> step,
                                         base::TimeDelta delay) {
  if (!scheduled_task_.PostTask(FROM_HERE, std::move(step), delay)) {
    LOG(ERROR) << "Unable to schedule the next step of the radio partition "
               << "copy.";
    processor_->ActionComplete(this, ErrorCode::kSuccess);
  }
}

void CopyRadioPartitionsAction::WaitBootCompletedOrSchedule() {
  if (!android::base::GetBoolProperty(kBootCompletedProp, false)) {
    Schedule([this] { WaitBootCompletedOrSchedule(); },
             kBootStateCheckInterval);
    return;
  }
  WaitSlotMarkedSuccessfulOrSchedule();
}

void CopyRadioPartitionsAction::WaitSlotMarkedSuccessfulOrSchedule() {
  if (!boot_control_->IsSlotMarkedSuccessful(current_slot_)) {
    Schedule([this] { WaitSlotMarkedSuccessfulOrSchedule(); },
             kBootStateCheckInterval);
    return;
  }
  if (!IsOtherSlotFreeToWrite()) {
    processor_->ActionComplete(this, ErrorCode::kSuccess);
    return;
  }
  source_chunk_.resize(kChunkSize);
  target_chunk_.resize(kChunkSize);
  CopyNextPartitionOrFinish();
}

bool CopyRadioPartitionsAction::IsOtherSlotFreeToWrite() const {
  const auto slot_name = BootControlInterface::SlotName(current_slot_);
  if (boot_control_->GetActiveBootSlot() != current_slot_) {
    LOG(INFO) << "Not copying radio partitions: the next boot does not use "
              << "slot " << slot_name << ".";
    return false;
  }
  int64_t next_operation = DeltaPerformer::kUpdateStateOperationInvalid;
  if (prefs_->Exists(kPrefsUpdateCompletedOnBootId) ||
      (prefs_->GetInt64(kPrefsUpdateStateNextOperation, &next_operation) &&
       next_operation > 0)) {
    LOG(INFO) << "Not copying radio partitions: an update is applied or can "
              << "be resumed.";
    return false;
  }
  std::string copied_build_and_slot;
  if (prefs_->GetString(kPrefsRadioPartitionsCopiedBuildAndSlot,
                        &copied_build_and_slot) &&
      copied_build_and_slot == BootedBuildAndSlot()) {
    LOG(INFO) << "Radio partitions are already copied from slot " << slot_name
              << " for this build.";
    return false;
  }
  return true;
}

std::string CopyRadioPartitionsAction::BootedBuildAndSlot() const {
  return BootControlInterface::SlotName(current_slot_) + " " +
         android::base::GetProperty(kBuildFingerprintProp, "") + " " +
         android::base::GetProperty(kVendorBuildFingerprintProp, "");
}

std::optional<CopyRadioPartitionsAction::PartitionCopy>
CopyRadioPartitionsAction::OpenPartitionCopy(
    const std::string& partition) const {
  const auto source_device = boot_control_->GetPartitionDevice(
      partition, current_slot_, current_slot_, true /* not_in_payload */);
  const auto target_device = boot_control_->GetPartitionDevice(
      partition, other_slot_, current_slot_, true /* not_in_payload */);
  if (!source_device || !target_device || source_device->is_dynamic ||
      target_device->is_dynamic) {
    LOG(ERROR) << "Radio partition " << partition
               << " is not a static partition on both slots.";
    return {};
  }
  if (!utils::SetBlockDeviceReadOnly(target_device->rw_device_path, false)) {
    LOG(ERROR) << "Unable to clear read-only flag on "
               << target_device->rw_device_path;
    return {};
  }
  auto source = OpenBlockDevice(source_device->readonly_device_path, O_RDONLY);
  auto target = OpenBlockDevice(target_device->rw_device_path, O_RDWR);
  if (source < 0 || target < 0) {
    return {};
  }
  const off64_t source_size = utils::BlockDevSize(source.get());
  const off64_t target_size = utils::BlockDevSize(target.get());
  if (source_size <= 0 || source_size != target_size) {
    LOG(ERROR) << "Radio partition " << partition << " has " << source_size
               << " bytes on slot "
               << BootControlInterface::SlotName(current_slot_) << " and "
               << target_size << " bytes on slot "
               << BootControlInterface::SlotName(other_slot_) << ".";
    return {};
  }
  return PartitionCopy{
      .source = std::move(source),
      .target = std::move(target),
      .size = source_size,
  };
}

void CopyRadioPartitionsAction::CopyNextPartitionOrFinish() {
  if (partition_index_ == partitions_.size()) {
    Finish();
    return;
  }
  copy_ = OpenPartitionCopy(partitions_[partition_index_]);
  if (!copy_) {
    EndPartition(Outcome::kFailed);
    return;
  }
  Schedule([this] { ProcessNextChunk(); });
}

void CopyRadioPartitionsAction::ProcessNextChunk() {
  if (copy_->offset == copy_->size) {
    FinishPass();
    return;
  }
  const size_t length =
      std::min<off64_t>(kChunkSize, copy_->size - copy_->offset);
  if (!ReadChunks(length)) {
    EndPartition(Outcome::kFailed);
    return;
  }
  if (!std::equal(source_chunk_.begin(),
                  source_chunk_.begin() + length,
                  target_chunk_.begin())) {
    if (copy_->pass == Pass::kVerify) {
      LOG(ERROR) << "Read back differs at offset " << copy_->offset << ".";
      EndPartition(Outcome::kFailed);
      return;
    }
    if (!utils::PWriteAll(
            copy_->target.get(), source_chunk_.data(), length, copy_->offset)) {
      PLOG(ERROR) << "Unable to write " << length << " bytes at offset "
                  << copy_->offset;
      EndPartition(Outcome::kFailed);
      return;
    }
    copy_->target_written = true;
  }
  copy_->offset += length;
  Schedule([this] { ProcessNextChunk(); });
}

bool CopyRadioPartitionsAction::ReadChunks(size_t length) {
  return ReadChunk(
             copy_->source.get(), &source_chunk_, length, copy_->offset) &&
         ReadChunk(copy_->target.get(), &target_chunk_, length, copy_->offset);
}

void CopyRadioPartitionsAction::FinishPass() {
  if (copy_->pass == Pass::kVerify) {
    EndPartition(Outcome::kCopied);
    return;
  }
  if (!copy_->target_written) {
    EndPartition(Outcome::kUnchanged);
    return;
  }
  if (fsync(copy_->target.get()) != 0) {
    PLOG(ERROR) << "Unable to sync the written radio partition";
    EndPartition(Outcome::kFailed);
    return;
  }
  const int drop_cache_error =
      posix_fadvise(copy_->target.get(), 0, 0, POSIX_FADV_DONTNEED);
  if (drop_cache_error != 0) {
    errno = drop_cache_error;
    PLOG(ERROR) << "Unable to drop the cached pages of the written radio "
                << "partition";
    EndPartition(Outcome::kFailed);
    return;
  }
  copy_->pass = Pass::kVerify;
  copy_->offset = 0;
  Schedule([this] { ProcessNextChunk(); });
}

void CopyRadioPartitionsAction::EndPartition(Outcome outcome) {
  LOG(INFO) << "Radio partition " << partitions_[partition_index_]
            << " of slot " << BootControlInterface::SlotName(other_slot_)
            << ": " << outcome;
  if (outcome == Outcome::kFailed) {
    all_succeeded_ = false;
  }
  copy_.reset();
  partition_index_++;
  CopyNextPartitionOrFinish();
}

void CopyRadioPartitionsAction::Finish() {
  if (!all_succeeded_) {
    LOG(WARNING) << "At least one radio partition failed to copy; not "
                 << "recording completion so the next start retries.";
  } else if (!prefs_->SetString(kPrefsRadioPartitionsCopiedBuildAndSlot,
                                BootedBuildAndSlot())) {
    LOG(WARNING) << "Unable to record the copied radio partitions; the next "
                 << "start compares them again.";
  }
  processor_->ActionComplete(this, ErrorCode::kSuccess);
}

}  // namespace chromeos_update_engine
