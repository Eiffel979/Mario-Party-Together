#include <doctest/doctest.h>

#include <string>

#include "mpt/server/json_in.h"
#include "mpt/server/room_service.h"

using namespace mpt::server;

TEST_CASE("request JSON: one object, integers only, no duplicates") {
  CHECK(parseObject(R"( {"a":[1,-0,true,null,{"b":"\u00e9"}]} )"));
  CHECK(parseObject(R"({"a":9007199254740991,"b":-9007199254740991})"));
  for (const char* bad : {"", "[]", "null", "{", R"({"a":1,"a":2})", R"({"x":{"a":1,"a":2}})", R"({"a":1.0})", R"({"a":1e2})",
                          R"({"a":9007199254740992})", R"({"a":-9007199254740992})", R"({"a":18446744073709551616})",
                          R"({"a":1e999})", R"({"a":"\ud800"})", "{\"a\":\"\xFF\"}", "\xEF\xBB\xBF{}", "{} {}", "{}x",
                          R"({"a":01})", "{\"a\":\"\n\"}", "// x\n{}"}) {
    CHECK_MESSAGE(!parseObject(bad), bad);
  }
  CHECK_FALSE(parseObject(std::string_view("{}\0x", 4)));
  const auto nested = [](std::size_t n) { return "{\"a\":" + std::string(n, '[') + std::string(n, ']') + "}"; };
  CHECK(parseObject(nested(7)));
  CHECK_FALSE(parseObject(nested(8)));
  CHECK_FALSE(parseObject("{\"a\":" + std::string(4000, '[')));
}

TEST_CASE("invite codes as people type them") {
  CHECK(normalizeCode("ABCD-EFGH") == "ABCDEFGH");
  CHECK(normalizeCode("abcdefgh") == "ABCDEFGH");
  CHECK(normalizeCode("oil0-1111") == "01101111");
  CHECK_FALSE(normalizeCode("ABCD-EFG"));
  CHECK_FALSE(normalizeCode("ABCD-EFGHJ"));
  CHECK_FALSE(normalizeCode("ABCD-EFGU"));  // U is not in Crockford's alphabet
}

TEST_CASE("precheck answers in one order: length, path, method, size") {
  const std::string long_path = "/" + std::string(1100, 'a');
  CHECK(precheck("GET", long_path, "", 9999)->status == 414);
  CHECK(precheck("GET", "/v1/nope", "", 9999)->status == 404);
  CHECK(precheck("PUT", "/v1/rooms", "", 9999)->status == 405);
  CHECK(precheck("", "/v1/attest", "", 0)->status == 405);
  CHECK(precheck("POST", "/v1/rooms", "", 4097)->status == 413);
  CHECK_FALSE(precheck("POST", "/v1/rooms", "", 4096));
}
