#include "wal.h"

#include "checksum.h"
#include "coding.h"

namespace strata {
namespace {
constexpr std::size_t kHeader = 8;
}

void WalWriter::append(std::string_view payload) {
  std::string length;
  put_fixed(length, static_cast<std::uint32_t>(payload.size()));
  std::string header;
  put_fixed(header, crc32c(payload, crc32c(length)));
  header += length;
  file_.append(header);
  file_.append(payload);
  file_.flush();
}

void replay_wal(const std::filesystem::path& path, bool allow_torn_tail,
                const std::function<void(std::string_view)>& fn) {
  const std::string data = read_file(path);
  std::string_view rest = data;
  while (!rest.empty()) {
    bool at_end = true;  // Is this the last thing in the file?
    if (rest.size() >= kHeader) {
      const auto crc = get_fixed<std::uint32_t>(rest.data());
      const auto length = get_fixed<std::uint32_t>(rest.data() + 4);
      if (length <= rest.size() - kHeader) {
        const std::string_view payload = rest.substr(kHeader, length);
        if (crc == crc32c(payload, crc32c(rest.substr(4, 4)))) {
          fn(payload);
          rest.remove_prefix(kHeader + length);
          continue;
        }
        // Some filesystems extend a file with zeros before the data arrives.
        at_end = rest.size() == kHeader + length || rest.find_first_not_of('\0') == std::string_view::npos;
      }
    }
    if (allow_torn_tail && at_end) return;
    throw CorruptionError("damaged record in " + path.string() + " at offset " +
                          std::to_string(data.size() - rest.size()));
  }
}

}  // namespace strata
