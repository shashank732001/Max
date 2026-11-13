// Parity runner for the gate port: replays the corpora generated from the Python gate (tools/gate_gen_*.py).
#pragma once
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "gate/types.hpp"

namespace max::gate::parity {

struct FnStats {
  size_t rows = 0, mismatches = 0, unimplemented = 0;
};

struct Mismatch {
  std::string corpus, fn;
  Json args, expected, actual;
};

struct Report {
  std::string corpus;
  size_t rows = 0, mismatches = 0, unimplemented = 0;
  std::map<std::string, FnStats> by_fn;
  std::vector<Mismatch> first;
};

/// corpus: "lib" | "helpers" | "assess" | "hits" | "stateful".  dir: tests/gate/corpus.  keep: mismatches to retain.
Report run(const std::string& corpus, const std::filesystem::path& dir, size_t keep = 10);

/// Differential-testing entry points (tools/gate_diff.py): inline-context assess row -> verdict array (or {"exc":..}),
/// and a whole stateful trace -> one result object per step (the "act" objects of the stateful corpus).
Json assess_row(const Json& row);
Json trace_acts(const Json& trace);

/// Pretty text of a report (totals, per function counts, first mismatches).
std::string format(const Report& r, size_t max_funcs = 200);

}  // namespace max::gate::parity
