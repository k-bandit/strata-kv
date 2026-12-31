// Benchmark: strata_bench [entries] [value_bytes] [directory]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "strata/db.h"

namespace {

using Clock = std::chrono::steady_clock;

std::string key_name(std::uint64_t i) {
  char buf[24];
  std::snprintf(buf, sizeof buf, "%016llu", static_cast<unsigned long long>(i));
  return buf;
}

// Runs op(i) for i in [0, n) across threads and prints throughput and latency.
void measure(const std::string& name, std::size_t n, std::size_t threads, const std::function<void(std::size_t)>& op) {
  std::vector<std::uint32_t> nanos(n);
  std::vector<std::thread> pool;
  const auto start = Clock::now();
  for (std::size_t t = 0; t < threads; ++t) {
    pool.emplace_back([&, t] {
      for (std::size_t i = t; i < n; i += threads) {
        const auto a = Clock::now();
        op(i);
        nanos[i] =
            static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - a).count());
      }
    });
  }
  for (auto& t : pool) t.join();
  const double secs = std::chrono::duration<double>(Clock::now() - start).count();
  std::sort(nanos.begin(), nanos.end());
  std::printf("| %-26s | %7zu | %11.0f | %8.1f | %8.1f |\n", name.c_str(), threads, static_cast<double>(n) / secs,
              nanos[n / 2] / 1000.0, nanos[n * 99 / 100] / 1000.0);
}

int run(int argc, char** argv) {
  const std::size_t n = argc > 1 ? std::stoul(argv[1]) : 1000000;
  const std::size_t value_bytes = argc > 2 ? std::stoul(argv[2]) : 100;
  if (n == 0) throw strata::Error("entries must be positive");
  const std::filesystem::path root = argc > 3 ? argv[3] : "strata_bench_data";
  if (std::filesystem::exists(root)) throw strata::Error(root.string() + " already exists; remove it first");

  std::mt19937_64 rng(42);
  std::string noise(1 << 20, '\0');
  for (char& c : noise) c = static_cast<char>(rng());
  const auto value = [&](std::size_t i) {
    return std::string_view(noise).substr(i * 31 % (noise.size() - value_bytes), value_bytes);
  };
  std::vector<std::uint32_t> order(n);
  std::iota(order.begin(), order.end(), 0u);
  std::shuffle(order.begin(), order.end(), rng);

  std::printf("%zu entries, 16-byte keys, %zu-byte values\n\n", n, value_bytes);
  std::printf("| %-26s | %7s | %11s | %8s | %8s |\n", "workload", "threads", "ops/s", "p50 us", "p99 us");
  std::printf("|:%s|%s:|%s:|%s:|%s:|\n", std::string(27, '-').c_str(), std::string(8, '-').c_str(),
              std::string(12, '-').c_str(), std::string(9, '-').c_str(), std::string(9, '-').c_str());
  {
    const auto db = strata::DB::open(root / "seq");
    measure("sequential write", n, 1, [&](std::size_t i) { db->put(key_name(i), value(i)); });
  }
  {
    const auto db = strata::DB::open(root / "random");
    // Even numbers only, so lookups of odd ones miss inside the key range.
    measure("random write", n, 1, [&](std::size_t i) { db->put(key_name(2ull * order[i]), value(i)); });
    db->flush();
    const strata::Stats s = db->stats();
    const double amplification = static_cast<double>(s.table_bytes) / static_cast<double>(s.user_bytes);
    for (const std::size_t threads : {1u, 4u}) {
      measure("random read", n, threads, [&](std::size_t i) {
        if (!db->get(key_name(2ull * order[n - 1 - i]))) throw strata::Error("lost key");
      });
    }
    measure("random read, missing key", n, 1, [&](std::size_t i) {
      if (db->get(key_name(2ull * order[i] + 1))) throw strata::Error("phantom key");
    });
    const auto it = db->iterator();
    it->seek_to_first();
    std::size_t seen = 0;
    measure("sequential scan", n, 1, [&](std::size_t) {
      seen += it->valid() ? 1 : 0;
      it->next();
    });
    if (seen != n || it->valid()) throw strata::Error("scan returned the wrong number of keys");
    std::printf("\nwrite amplification of the random load: %.1fx (tables), plus 1x for the log\n\n", amplification);
  }
  const std::size_t synced = std::min<std::size_t>(n, 4000);
  for (const std::size_t threads : {1u, 4u, 16u}) {
    const auto db = strata::DB::open(root / ("sync" + std::to_string(threads)));
    measure("synced write", synced, threads, [&](std::size_t i) { db->put(key_name(i), value(i), {.sync = true}); });
    std::printf("  %.1f writes per device sync\n",
                static_cast<double>(synced) / static_cast<double>(db->stats().wal_syncs));
  }
  std::filesystem::remove_all(root);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run(argc, argv);
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << '\n';
    return 1;
  }
}
