// Throughput benchmark: bench [num_keys] [dir]

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "persistkv/db.h"
#include "persistkv/file.h"
#include "persistkv/sync.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace pkv;

namespace {

using Clock = std::chrono::steady_clock;

// Microsecond timestamps for per-operation latency. MinGW g++ 6.3's
// steady_clock only ticks once per millisecond, so Windows uses the
// performance counter directly.
#ifdef _WIN32
double nowMicros() {
  static const double us_per_tick = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return 1e6 / static_cast<double>(f.QuadPart);
  }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return static_cast<double>(c.QuadPart) * us_per_tick;
}
#else
double nowMicros() { return std::chrono::duration<double, std::micro>(Clock::now().time_since_epoch()).count(); }
#endif

std::string key(int i) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "user%010d", i);
  return buf;
}

template <typename F>
void timeIt(const char* name, long ops, F&& fn) {
  auto start = Clock::now();
  fn();
  double secs = std::chrono::duration<double>(Clock::now() - start).count();
  std::printf("%-34s %9ld ops %8.3f s %12.0f ops/s\n", name, ops, secs, ops / secs);
}

// Latency at quantile q (0..1) of sorted samples, in microseconds.
double quantile(const std::vector<double>& sorted, double q) {
  size_t i = static_cast<size_t>(q * (sorted.size() - 1) + 0.5);
  return sorted[std::min(i, sorted.size() - 1)];
}

// Durable puts (fsync before acknowledging) from 1..32 threads, with group
// commit on and off. Every put is timed individually, from the call until it
// returns, so latency includes queueing behind other writers.
void groupCommitBench(const std::string& dir, int commits) {
  std::printf("Durable puts (100-byte values, fsync before each acknowledgement), %d per configuration\n",
              commits);
  std::printf("%-12s %7s %10s %8s %6s %9s %9s %9s %9s\n", "group commit", "threads", "ops/s", "fsyncs",
              "group", "p50 us", "p90 us", "p99 us", "max us");
  for (bool group : {false, true}) {
    for (int threads : {1, 2, 4, 8, 16, 32}) {
      DB::destroy(dir);
      Options o;
      o.group_commit = group;
      DB db(dir, o);
      const int per_thread = commits / threads;
      std::vector<std::vector<double>> lat(threads);
      auto start = Clock::now();
      std::vector<std::unique_ptr<Thread>> pool;
      for (int t = 0; t < threads; t++) {
        pool.emplace_back(new Thread());
        pool.back()->start([&, t] {
          const std::string value(100, 'v');
          lat[t].reserve(per_thread);
          for (int i = 0; i < per_thread; i++) {
            double t0 = nowMicros();
            db.put(key(t * per_thread + i), value);
            lat[t].push_back(nowMicros() - t0);
          }
        });
      }
      for (auto& th : pool) th->join();
      double secs = std::chrono::duration<double>(Clock::now() - start).count();

      std::vector<double> all;
      for (auto& v : lat) all.insert(all.end(), v.begin(), v.end());
      std::sort(all.begin(), all.end());
      DBStats st = db.stats();
      std::printf("%-12s %7d %10.0f %8s %6.1f %9.0f %9.0f %9.0f %9.0f\n", group ? "on" : "off", threads,
                  all.size() / secs, std::to_string(st.commit_groups).c_str(),
                  static_cast<double>(st.commit_batches) / st.commit_groups, quantile(all, 0.50),
                  quantile(all, 0.90), quantile(all, 0.99), all.back());
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  // bench group [dir] [commits]: only the group commit comparison.
  if (argc > 1 && std::string(argv[1]) == "group") {
    std::string dir = argc > 2 ? argv[2] : "bench_data";
    makeDir(dir);
    groupCommitBench(dir, argc > 3 ? std::atoi(argv[3]) : 3200);
    DB::destroy(dir);
    return 0;
  }
  int n = argc > 1 ? std::atoi(argv[1]) : 200000;
  std::string dir = argc > 2 ? argv[2] : "bench_data";
  makeDir(dir);
  DB::destroy(dir);

  std::vector<int> ids(n);
  for (int i = 0; i < n; i++) ids[i] = i;
  std::mt19937 rng(1);
  std::shuffle(ids.begin(), ids.end(), rng);
  const std::string value(100, 'v');

  {
    Options o;
    o.sync_writes = false;
    DB db(dir, o);

    timeIt("random put (no fsync/op)", n, [&] {
      for (int id : ids) db.put(key(id), value);
    });
    timeIt("random get", n, [&] {
      std::string v;
      for (int id : ids) {
        if (!db.get(key(id), &v)) std::abort();
      }
    });
    const int scans = 2000, scan_len = 100;
    timeIt("range scan (100 keys each)", scans, [&] {
      long total = 0;
      for (int i = 0; i < scans; i++) {
        db.scan(key(rng() % n), "", [&](const std::string&, const std::string&) { return ++total % scan_len != 0; });
      }
    });
    timeIt("random delete (half the keys)", n / 2, [&] {
      for (int i = 0; i < n / 2; i++) db.remove(key(ids[i]));
    });
    DBStats s = db.stats();
    std::printf("\nheight=%u pages=%u keys=%s checkpoints=%s integrity=%s\n\n", s.height, s.pages,
                std::to_string(s.keys).c_str(), std::to_string(s.checkpoints).c_str(),
                db.checkIntegrity().empty() ? "OK" : "FAILED");
  }

  {
    Options o;
    o.sync_writes = true;
    DB db(dir, o);
    const int m = 500;
    timeIt("durable put (fsync every write)", m, [&] {
      for (int i = 0; i < m; i++) db.put(key(n + i), value);
    });
    const int batches = 200, per_batch = 100;
    timeIt("durable put, WriteBatch of 100", batches * per_batch, [&] {
      for (int b = 0; b < batches; b++) {
        WriteBatch batch;
        for (int i = 0; i < per_batch; i++) batch.put(key(n + m + b * per_batch + i), value);
        db.write(batch);
      }
    });
  }

  std::printf("\n");
  groupCommitBench(dir, 3200);
  return 0;
}
