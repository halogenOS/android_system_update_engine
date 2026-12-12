//
// Copyright (C) 2016 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//

#include "update_engine/common/file_fetcher.h"

#include <unistd.h>

#include <algorithm>
#include <limits>
#include <string>

#include <base/bind.h>
#include <base/format_macros.h>
#include <base/location.h>
#include <base/logging.h>
#include <android-base/stringprintf.h>
#include <brillo/streams/file_stream.h>

#include "update_engine/common/utils.h"

using std::string;

namespace {

constexpr base::TimeDelta kMinMeasurementWindow =
    base::TimeDelta::FromMilliseconds(50);
constexpr base::TimeDelta kMaxChunkDuration =
    base::TimeDelta::FromMilliseconds(100);
constexpr size_t kMinWindowReads = 4;

size_t ComputeMaxReadBufferSize(size_t initial_size) {
  const long pages = sysconf(_SC_PHYS_PAGES);
  const long page_size = sysconf(_SC_PAGESIZE);
  if (pages <= 0 || page_size <= 0) {
    return initial_size * 256;
  }

  const uint64_t pages_u64 = static_cast<uint64_t>(pages);
  const uint64_t page_size_u64 = static_cast<uint64_t>(page_size);
  if (pages_u64 > std::numeric_limits<uint64_t>::max() / page_size_u64) {
    return std::numeric_limits<size_t>::max();
  }

  const uint64_t derived = (pages_u64 * page_size_u64) / 512;
  return static_cast<size_t>(std::clamp<uint64_t>(
      derived, initial_size, std::numeric_limits<size_t>::max()));
}

size_t MaxReadBufferSize(size_t initial_size) {
  static const size_t max_size = ComputeMaxReadBufferSize(initial_size);
  return max_size;
}

}  // namespace

namespace chromeos_update_engine {

// static
bool FileFetcher::SupportedUrl(const string& url) {
  // Note that we require the file path to start with a "/".
  return (android::base::StartsWith(ToLower(url), "file:///") ||
          android::base::StartsWith(ToLower(url), "fd://"));
}

FileFetcher::~FileFetcher() {
  LOG_IF(ERROR, transfer_in_progress_)
      << "Destroying the fetcher while a transfer is in progress.";
  CleanUp();
}

// Begins the transfer, which must not have already been started.
void FileFetcher::BeginTransfer(const string& url) {
  CHECK(!transfer_in_progress_);

  if (!SupportedUrl(url)) {
    LOG(ERROR) << "Unsupported file URL: " << url;
    // No HTTP error code when the URL is not supported.
    http_response_code_ = 0;
    CleanUp();
    if (delegate_)
      delegate_->TransferComplete(this, false);
    return;
  }

  string file_path;

  if (android::base::StartsWith(ToLower(url), "fd://")) {
    int fd = std::stoi(url.substr(strlen("fd://")));
    file_path = url;
    stream_ = brillo::FileStream::FromFileDescriptor(fd, false, nullptr);
  } else {
    file_path = url.substr(strlen("file://"));
    stream_ =
        brillo::FileStream::Open(base::FilePath(file_path),
                                 brillo::Stream::AccessMode::READ,
                                 brillo::FileStream::Disposition::OPEN_EXISTING,
                                 nullptr);
  }

  if (!stream_) {
    LOG(ERROR) << "Couldn't open " << file_path;
    http_response_code_ = kHttpResponseNotFound;
    CleanUp();
    if (delegate_)
      delegate_->TransferComplete(this, false);
    return;
  }
  http_response_code_ = kHttpResponseOk;

  if (offset_)
    stream_->SetPosition(offset_, nullptr);
  bytes_copied_ = 0;
  ResetReadBufferTuning();
  transfer_in_progress_ = true;
  ScheduleRead();
}

void FileFetcher::TerminateTransfer() {
  CleanUp();
  if (delegate_) {
    // Note that after the callback returns this object may be destroyed.
    delegate_->TransferTerminated(this);
  }
}

void FileFetcher::ScheduleRead() {
  if (transfer_paused_ || ongoing_read_ || !transfer_in_progress_)
    return;

  if (buffer_.size() != read_buffer_size_) {
    buffer_.resize(read_buffer_size_);
    if (tuning_state_ == TuningState::kSettled &&
        buffer_.capacity() > read_buffer_size_) {
      buffer_.shrink_to_fit();
    }
  }
  size_t bytes_to_read = buffer_.size();
  if (data_length_ >= 0) {
    bytes_to_read = std::min(static_cast<uint64_t>(bytes_to_read),
                             data_length_ - bytes_copied_);
  }

  if (!bytes_to_read) {
    OnReadDoneCallback(0);
    return;
  }

  last_requested_read_size_ = bytes_to_read;
  measure_current_read_ =
      tuning_state_ == TuningState::kGrowing &&
      bytes_to_read == read_buffer_size_;
  if (measure_current_read_) {
    chunk_started_at_ = clock_.GetMonotonicTime();
  }

  ongoing_read_ = stream_->ReadAsync(
      buffer_.data(),
      bytes_to_read,
      base::Bind(&FileFetcher::OnReadDoneCallback, base::Unretained(this)),
      base::Bind(&FileFetcher::OnReadErrorCallback, base::Unretained(this)),
      nullptr);

  if (!ongoing_read_) {
    LOG(ERROR) << "Unable to schedule an asynchronous read from the stream.";
    CleanUp();
    if (delegate_)
      delegate_->TransferComplete(this, false);
  }
}

void FileFetcher::OnReadDoneCallback(size_t bytes_read) {
  const base::Time chunk_started_at = chunk_started_at_;
  const size_t requested_read_size = last_requested_read_size_;
  ongoing_read_ = false;
  if (bytes_read == 0) {
    CleanUp();
    if (delegate_)
      delegate_->TransferComplete(this, true);
  } else {
    bytes_copied_ += bytes_read;
    if (delegate_ &&
        !delegate_->ReceivedBytes(this, buffer_.data(), bytes_read))
      return;
    if (!ongoing_read_) {
      const bool should_measure = measure_current_read_;
      measure_current_read_ = false;
      if (!transfer_paused_ && should_measure &&
          bytes_read == requested_read_size) {
        RecordReadSample(bytes_read,
                         clock_.GetMonotonicTime() - chunk_started_at);
      }
    }
    ScheduleRead();
  }
}

void FileFetcher::OnReadErrorCallback(const brillo::Error* error) {
  LOG(ERROR) << "Asynchronous read failed: " << error->GetMessage();
  CleanUp();
  if (delegate_)
    delegate_->TransferComplete(this, false);
}

void FileFetcher::Pause() {
  if (transfer_paused_) {
    LOG(ERROR) << "Fetcher already paused.";
    return;
  }
  transfer_paused_ = true;
  ResetMeasurementWindow();
}

void FileFetcher::Unpause() {
  if (!transfer_paused_) {
    LOG(ERROR) << "Resume attempted when fetcher not paused.";
    return;
  }
  transfer_paused_ = false;
  ResetMeasurementWindow();
  ScheduleRead();
}

void FileFetcher::ResetMeasurementWindow() {
  window_bytes_ = 0;
  window_duration_ = base::TimeDelta();
  window_reads_ = 0;
  measure_current_read_ = false;
}

void FileFetcher::ResetReadBufferTuning() {
  read_buffer_size_ = kInitialReadBufferSize;
  best_buffer_size_ = kInitialReadBufferSize;
  best_throughput_bps_ = 0.0;
  tuning_state_ = TuningState::kGrowing;
  last_requested_read_size_ = 0;
  ResetMeasurementWindow();
}

void FileFetcher::RecordReadSample(size_t bytes_read, base::TimeDelta elapsed) {
  if (tuning_state_ != TuningState::kGrowing)
    return;

  if (elapsed > base::TimeDelta()) {
    window_duration_ += elapsed;
  }
  window_bytes_ += bytes_read;
  window_reads_++;

  if (window_duration_ < kMinMeasurementWindow ||
      window_reads_ < kMinWindowReads) {
    return;
  }

  const base::TimeDelta avg_chunk_time =
      window_duration_ / static_cast<int64_t>(window_reads_);
  const double window_bps =
      static_cast<double>(window_bytes_) / window_duration_.InSecondsF();
  ResetMeasurementWindow();

  if (window_bps >= best_throughput_bps_) {
    best_throughput_bps_ = window_bps;
    best_buffer_size_ = read_buffer_size_;
    const size_t max_read_buffer_size =
        MaxReadBufferSize(kInitialReadBufferSize);
    if (avg_chunk_time < kMaxChunkDuration &&
        read_buffer_size_ <= max_read_buffer_size / 2) {
      read_buffer_size_ *= 2;
    } else {
      tuning_state_ = TuningState::kSettled;
      LOG(INFO) << "FileFetcher settled on read buffer size "
                << read_buffer_size_ << " bytes";
    }
  } else {
    read_buffer_size_ = best_buffer_size_;
    tuning_state_ = TuningState::kSettled;
    LOG(INFO) << "FileFetcher settled on read buffer size "
              << read_buffer_size_ << " bytes";
  }
}

void FileFetcher::CleanUp() {
  if (stream_) {
    stream_->CancelPendingAsyncOperations();
    stream_->CloseBlocking(nullptr);
    stream_.reset();
  }
  // Destroying the |stream_| releases the callback, so we don't have any
  // ongoing read at this point.
  ongoing_read_ = false;
  buffer_ = brillo::Blob();
  ResetReadBufferTuning();

  transfer_in_progress_ = false;
  transfer_paused_ = false;
}
}  // namespace chromeos_update_engine
