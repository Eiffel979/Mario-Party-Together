// Runs the request fuzz target without libFuzzer: over every file or directory given on the
// command line (a corpus, or .hex files of byte pairs), then over seeded mutations of valid
// request sequences, so every compiler and CI job exercises it as a plain test.
//
//   mpt_room_fuzz_replay [--iterations N] [path...]

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <crtdbg.h>
#endif

#include "fuzz_steps.h"
#include "mpt/net/sim/sim_rng.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);
extern std::uint64_t g_mpt_fuzz_case;  // fuzz_requests.cpp

namespace {

using Bytes = std::vector<std::uint8_t>;
using mpt::net::sim::SimRng;
using mpt::server::fuzz::Op;

void step(Bytes& out, Op op, std::string body, std::uint8_t from = 0, std::uint8_t time = 0) {
  std::size_t code = body.size();
  if (code >= 128) {  // lengths above 127 are multiples of 16
    body.resize((body.size() + 15) / 16 * 16, ' ');
    code = body.size() / 16 + 127;
  }
  out.insert(out.end(), {static_cast<std::uint8_t>(op), from, time, static_cast<std::uint8_t>(code)});
  out.insert(out.end(), body.begin(), body.end());
}

std::string publishBody(std::string_view name, std::string_view more) {
  const std::string h(64, 'a');
  return R"({"name":")" + std::string(name) +
         R"(","visibility":"public","title":"mp4","ruleset_summary":{"preset":"Star Market","options":["20 turns"]},)"
         R"("seats":{"total":4,"humans":1,"cpus":2,"free":1},"app_version":"1.0+abc","protocol_version":"1.0",)"
         R"("platform":"windows-x64","dump_sha256":")" + h + R"(","build_id":"mp4-0123456789abcdef","module_sha256":")" + h +
         R"(","region":"eu","nat":"unknown","host_key":")" + h + R"(",)" + std::string(more) + "}";
}

std::vector<Bytes> seeds() {
  const std::string h(64, 'b');
  const std::string candidates =
      R"("candidates":[{"kind":"server_reflexive","ip":"192.0.2.1","port":40000},{"kind":"lan","ip":"fe80::1","port":1},)"
      R"({"kind":"manual","ip":"192.0.2.1","port":65535}])";
  const std::string join = R"({"invite_code":"RMT0-0000","nat":"endpoint_dependent","candidates":[)"
                           R"({"kind":"manual","ip":"192.0.2.2","port":40000},{"kind":"upnp","ip":"2001:db8::1:0:0:1","port":9}]})";
  std::vector<Bytes> out;
  Bytes life;  // a whole room: publish, look up, list, join, events, patch, report, close
  step(life, Op::publish, publishBody("Friday party", "\"password\":null," + candidates));
  step(life, Op::invite, "", 1);
  step(life, Op::list, "title=mp4&region=eu&app_version=1.0%2Babc", 2);
  step(life, Op::join, join, 1);
  // Source 3 is 2001:db8::1: one address in its /64, one beside it.
  step(life, Op::join, R"({"invite_code":"RMT0-0000","nat":"unknown","candidates":[{"kind":"manual","ip":"2001:db8::9:9","port":1},)"
                       R"({"kind":"upnp","ip":"2001:db8:0:1::1","port":2}]})", 3);
  step(life, Op::events, "after=0", 0, 4);
  step(life, Op::patch, R"({"seats":{"total":4,"humans":2,"cpus":2,"free":0},"state":"running","nat":"unknown",)" + candidates + "}");
  for (std::uint8_t from : {std::uint8_t{4}, std::uint8_t{5}, std::uint8_t{6}}) step(life, Op::report, R"({"reason":"name"})", from);
  step(life, Op::attest, "", 3);
  step(life, Op::events, "after=1", 0, 5);
  step(life, Op::close, "");
  out.push_back(life);

  Bytes secret;
  step(secret, Op::publish, publishBody("\xC3\x89t\xC3\xA9 \\ud83c\\udfb2 e\xCC\x81",
                                        R"("password":{"salt":")" + std::string(32, '1') + R"(","verifier":")" + h + R"("},)" +
                                            candidates + R"(,"attest_tokens":[")" + h + "\"]"));
  step(secret, Op::join, R"({"room_id":")" + std::string(32, 'c') + R"(","verifier":")" + h + R"(","nat":"unknown","candidates":[]})", 1);
  step(secret, Op::list, "", 1, 6);
  out.push_back(secret);

  Bytes raw;
  step(raw, Op::raw, "GET\n/v1/rooms\ntitle=mp4\n\n\n");
  step(raw, Op::raw, "POST\n/v1/join\n\napplication/json; charset=utf-8\n\n{\"a\":[1,-2,true,null,{\"b\":\"\\u00e9\\n\"}]}");
  step(raw, Op::raw, "DELETE\n/v1/rooms/" + std::string(32, 'd') + "\n\n\nBearer " + h + "\n");
  step(raw, Op::raw, "GET\n/v1/invites/abcd-efgh\n\n\n\n", 3, 7);
  out.push_back(raw);
  out.push_back({});
  return out;
}

Bytes mutate(const Bytes& seed, SimRng& rng) {
  static const std::string_view kTokens[] = {
      "\"", "\\", "\\u0000", "\\ud800", "{", "}", "[", "]", ",", ":", "null", "true", "-", "0", "1e9", "99999999999999999999",
      "\xEF\xBB\xBF", "\xE2\x80\xAE", "\xCC\x81", "\xF0\x9F\x8E\xB2", "\xFF", "%", "%00", "&", "=", "::", "ffff:", ".", "255",
      "fuck", "sh1t", "\"candidates\":", "\"attest_tokens\":[]"};
  Bytes b = seed;
  for (std::uint64_t edits = 1 + rng.below(6); edits > 0; --edits) {
    const std::size_t at = static_cast<std::size_t>(rng.below(b.size() + 1));
    const auto where = b.begin() + static_cast<std::ptrdiff_t>(at);
    const auto length = static_cast<std::ptrdiff_t>(rng.below(std::min<std::size_t>(48, b.size() - at) + 1));
    switch (rng.below(6)) {
      case 0:
        if (at < b.size()) b[at] ^= static_cast<std::uint8_t>(1u << rng.below(8));
        break;
      case 1:
        if (at < b.size()) b[at] = static_cast<std::uint8_t>(rng.next());
        break;
      case 2: b.erase(where, where + length); break;
      case 3: {
        const Bytes copy(where, where + length);
        b.insert(b.begin() + static_cast<std::ptrdiff_t>(rng.below(b.size() + 1)), copy.begin(), copy.end());
        break;
      }
      case 4: {  // overwrite, which keeps the steps after it aligned
        const std::string_view t = kTokens[rng.below(std::size(kTokens))];
        for (std::size_t i = 0; i < t.size() && at + i < b.size(); ++i) b[at + i] = static_cast<std::uint8_t>(t[i]);
        break;
      }
      default: {
        const std::string_view t = kTokens[rng.below(std::size(kTokens))];
        b.insert(where, t.begin(), t.end());
        break;
      }
    }
  }
  return b;
}

// .hex files hold byte pairs; '#' starts a comment. Anything else is run as it is.
Bytes readInput(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  const Bytes raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (p.extension() != ".hex") return raw;
  Bytes out;
  std::string digits;
  bool comment = false;
  for (std::uint8_t c : raw) {
    if (c == '#') comment = true;
    if (c == '\n') comment = false;
    if (comment || std::string_view("0123456789abcdefABCDEF").find(static_cast<char>(c)) == std::string_view::npos) continue;
    digits += static_cast<char>(c);
    if (digits.size() == 2) {
      out.push_back(static_cast<std::uint8_t>(std::strtoul(digits.c_str(), nullptr, 16)));
      digits.clear();
    }
  }
  return out;
}

// A failed check aborts. A Windows debug build would then open a modal dialog and hang the run:
// send every CRT report to stderr instead (as net/fuzz/replay_main.cpp does).
void neverOpenDialogs() {
#if defined(_WIN32)
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#if defined(_DEBUG)
  for (int type : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
    _CrtSetReportMode(type, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(type, _CRTDBG_FILE_STDERR);
  }
#endif
#endif
}

}  // namespace

int main(int argc, char** argv) {
  neverOpenDialogs();
  std::uint64_t iterations = 200'000;
  std::size_t files = 0;
  const auto run = [](const Bytes& b) { LLVMFuzzerTestOneInput(b.data(), b.size()); };
  for (int i = 1; i < argc; ++i) {
    if (std::string_view(argv[i]) == "--iterations" && i + 1 < argc) {
      iterations = std::strtoull(argv[++i], nullptr, 10);
    } else if (std::filesystem::is_directory(argv[i])) {
      for (const auto& e : std::filesystem::recursive_directory_iterator(argv[i])) {
        if (!e.is_regular_file()) continue;
        run(readInput(e.path()));
        ++files;
      }
    } else {
      run(readInput(argv[i]));
      ++files;
    }
  }
  const auto base = seeds();
  for (const Bytes& s : base) run(s);
  SimRng rng(20261224);
  for (std::uint64_t i = 0; i < iterations; ++i) {
    g_mpt_fuzz_case = i;
    run(mutate(base[rng.below(base.size())], rng));
  }
  std::printf("fuzz replay: %zu files, %zu seeds, %llu mutations, no failures\n", files, base.size(),
              static_cast<unsigned long long>(iterations));
  return 0;
}
