// Offline diagnostics only. No information is fed back into the simulated CPU.
#include "lab4_profile.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <unordered_map>

namespace {
struct Profile {
  uint64_t loads = 0, dc_misses = 0, mlc_misses = 0;
  uint64_t previous = 0, transitions = 0, next_lines = 0;
  std::unordered_map<uint64_t, uint64_t> addresses;
  std::unordered_map<int64_t, uint64_t> deltas;
};
struct State {
  std::map<uint64_t, Profile> pcs;
  uint64_t base_instructions = 0, base_fetched = 0;
};
State& state() {
  static State value;
  return value;
}
FILE* open_output(const char* name, const char* mode) {
  FILE* file = std::fopen(name, mode);
  if (!file) { std::perror(name); std::exit(2); }
  return file;
}
void close_output(FILE* file) {
  if (std::ferror(file) || std::fclose(file)) {
    std::perror("lab4 profile output");
    std::exit(2);
  }
}
}

extern "C" void lab4_load(uint64_t pc, uint64_t address) {
  Profile& p = state().pcs[pc];
  if (p.loads) {
    ++p.transitions;
    ++p.deltas[static_cast<int64_t>(address - p.previous)];
    // golden_cove uses 64-byte cache lines. Repeated accesses within a line
    // remain in the denominator, making this a strict next-line classifier.
    if (address / 64 == p.previous / 64 + 1) ++p.next_lines;
  }
  p.previous = address;
  ++p.loads;
  ++p.addresses[address];
}
extern "C" void lab4_miss(uint64_t pc, int level) {
  Profile& p = state().pcs[pc];
  if (level == 0) ++p.dc_misses;
  else ++p.mlc_misses;
}
extern "C" void lab4_reset(uint64_t instructions, uint64_t fetched) {
  State& s = state();
  s.pcs.clear();
  s.base_instructions = instructions;
  s.base_fetched = fetched;
}
extern "C" void lab4_finish(uint64_t instructions, uint64_t fetched) {
  State& s = state();
  FILE* counts = open_output("lab4_pcs.csv", "w");
  FILE* deltas = open_output("lab4_deltas.csv", "w");
  FILE* addresses = open_output("lab4_addresses.bin", "wb");
  std::fprintf(counts, "pc,loads,dcache_misses,mlc_misses,unique_addresses,transitions,next_lines\n");
  std::fprintf(deltas, "pc,delta,count\n");
  for (const auto& entry : s.pcs) {
    const auto pc = entry.first;
    const auto& p = entry.second;
    std::fprintf(counts, "0x%llx,%llu,%llu,%llu,%zu,%llu,%llu\n",
      (unsigned long long)pc, (unsigned long long)p.loads,
      (unsigned long long)p.dc_misses, (unsigned long long)p.mlc_misses,
      p.addresses.size(), (unsigned long long)p.transitions,
      (unsigned long long)p.next_lines);
    for (const auto& d : p.deltas)
      std::fprintf(deltas, "0x%llx,%lld,%llu\n", (unsigned long long)pc,
                   (long long)d.first, (unsigned long long)d.second);
    // Three native uint64s per record on the x86-64 simulation host.
    for (const auto& a : p.addresses) {
      const uint64_t record[] = {pc, a.first, a.second};
      if (std::fwrite(record, sizeof(record), 1, addresses) != 1) {
        std::perror("lab4_addresses.bin"); std::exit(2);
      }
    }
  }
  close_output(counts); close_output(deltas); close_output(addresses);
  // Written last as a completion marker. Aggregation rejects incomplete runs.
  FILE* meta = open_output("lab4_meta.csv", "w");
  std::fprintf(meta, "instructions,fetched_instructions\n%llu,%llu\n",
    (unsigned long long)(instructions - s.base_instructions),
    (unsigned long long)(fetched - s.base_fetched));
  close_output(meta);
}
