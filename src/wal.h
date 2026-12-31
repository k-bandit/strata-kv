// Write-ahead log. Each record is [crc32c][length][payload], where the checksum
// covers the length and the payload.
#pragma once

#include <filesystem>
#include <functional>
#include <string_view>

#include "file.h"

namespace strata {

class WalWriter {
 public:
  explicit WalWriter(const std::filesystem::path& path) : file_(path) {}
  // Once this returns, the record survives a crash of the process.
  void append(std::string_view payload);
  // Once this returns, all earlier records survive a power loss.
  void sync() { file_.sync(); }

 private:
  WritableFile file_;
};

// Calls `fn` with each payload in order.
//
// A crash can leave a partly written record at the end of the newest log. With
// allow_torn_tail that record is dropped: it was never acknowledged as durable.
// Damage anywhere else means acknowledged data was lost, so it throws.
void replay_wal(const std::filesystem::path& path, bool allow_torn_tail,
                const std::function<void(std::string_view)>& fn);

}  // namespace strata
