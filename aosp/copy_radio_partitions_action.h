//
// SPDX-FileCopyrightText: The halogenOS Project
// SPDX-License-Identifier: Apache-2.0
//

#ifndef UPDATE_ENGINE_AOSP_COPY_RADIO_PARTITIONS_ACTION_H_
#define UPDATE_ENGINE_AOSP_COPY_RADIO_PARTITIONS_ACTION_H_

#include <sys/types.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

#include <android-base/unique_fd.h>
#include <base/time/time.h>

#include "update_engine/common/action.h"
#include "update_engine/common/boot_control_interface.h"
#include "update_engine/common/prefs_interface.h"
#include "update_engine/common/scoped_task_id.h"

namespace chromeos_update_engine {

class CopyRadioPartitionsAction : public AbstractAction {
 public:
  CopyRadioPartitionsAction(PrefsInterface* prefs,
                            BootControlInterface* boot_control);

  void PerformAction() override;
  void TerminateProcessing() override;

  static std::string StaticType() { return "CopyRadioPartitionsAction"; }
  std::string Type() const override { return StaticType(); }

 private:
  enum class Pass { kCopy, kVerify };
  enum class Outcome { kUnchanged, kCopied, kFailed };
  friend std::ostream& operator<<(std::ostream& out, Outcome outcome);

  struct PartitionCopy {
    android::base::unique_fd source;
    android::base::unique_fd target;
    off64_t size;
    off64_t offset{0};
    Pass pass{Pass::kCopy};
    bool target_written{false};
  };

  void Schedule(std::function<void()> step, base::TimeDelta delay = {});
  void WaitBootCompletedOrSchedule();
  void WaitSlotMarkedSuccessfulOrSchedule();
  bool IsOtherSlotFreeToWrite() const;
  std::string BootedBuildAndSlot() const;
  std::optional<PartitionCopy> OpenPartitionCopy(
      const std::string& partition) const;
  void CopyNextPartitionOrFinish();
  void ProcessNextChunk();
  bool ReadChunks(size_t length);
  void FinishPass();
  void EndPartition(Outcome outcome);
  void Finish();

  PrefsInterface* prefs_;
  BootControlInterface* boot_control_;
  const BootControlInterface::Slot current_slot_;
  const BootControlInterface::Slot other_slot_;
  std::vector<std::string> partitions_;
  size_t partition_index_{0};
  bool all_succeeded_{true};
  std::optional<PartitionCopy> copy_;
  std::vector<uint8_t> source_chunk_;
  std::vector<uint8_t> target_chunk_;
  ScopedTaskId scheduled_task_;
};

}  // namespace chromeos_update_engine

#endif  // UPDATE_ENGINE_AOSP_COPY_RADIO_PARTITIONS_ACTION_H_
