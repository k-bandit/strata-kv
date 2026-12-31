// Small command-line client.
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "strata/db.h"

namespace {

int usage() {
  std::cerr << "usage: strata_cli <directory> <command>\n"
               "  put <key> <value>   store a value\n"
               "  get <key>           print a value (exit code 1 if missing)\n"
               "  del <key>           delete a key\n"
               "  scan [from] [to]    print keys in [from, to)\n"
               "  compact             reclaim space\n"
               "  stats               show the table layout\n";
  return 2;
}

int run(const std::string& dir, const std::vector<std::string>& args) {
  const auto db = strata::DB::open(dir);
  const std::string& cmd = args[0];
  const std::size_t n = args.size() - 1;
  if (cmd == "put" && n == 2) {
    db->put(args[1], args[2], {.sync = true});
  } else if (cmd == "get" && n == 1) {
    const auto value = db->get(args[1]);
    if (!value) return 1;
    std::cout << *value << '\n';
  } else if (cmd == "del" && n == 1) {
    db->del(args[1], {.sync = true});
  } else if (cmd == "scan" && n <= 2) {
    const auto it = db->iterator();
    for (n > 0 ? it->seek(args[1]) : it->seek_to_first(); it->valid(); it->next()) {
      if (n == 2 && it->key() >= args[2]) break;
      std::cout << it->key() << '\t' << it->value() << '\n';
    }
  } else if (cmd == "compact" && n == 0) {
    db->compact();
  } else if (cmd == "stats" && n == 0) {
    const strata::Stats s = db->stats();
    for (std::size_t i = 0; i < s.files_per_level.size(); ++i) {
      std::cout << "level " << i << ": " << s.files_per_level[i] << " tables, " << s.bytes_per_level[i] << " bytes\n";
    }
  } else {
    return usage();
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return usage();
  try {
    return run(argv[1], {argv + 2, argv + argc});
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << '\n';
    return 3;
  }
}
