#include "src/js.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>

#include "src/hash.h"
#include "src/sse.h"

namespace featurehub::internal {
namespace {

TEST(Js, Numbers) {
  EXPECT_EQ(JsNumberToString(3.0), "3");
  EXPECT_EQ(JsNumberToString(-0.0), "0");
  EXPECT_EQ(JsNumberToString(0.1), "0.1");
  EXPECT_EQ(JsNumberToString(0.1 + 0.2), "0.30000000000000004");
  EXPECT_EQ(JsNumberToString(507598.258978), "507598.258978");
  EXPECT_EQ(JsNumberToString(-16746.43), "-16746.43");
  EXPECT_EQ(JsNumberToString(1200), "1200");
  EXPECT_EQ(JsNumberToString(123456789012345680000.0), "123456789012345680000");
  EXPECT_EQ(JsNumberToString(1e21), "1e+21");
  EXPECT_EQ(JsNumberToString(1.5e300), "1.5e+300");
  EXPECT_EQ(JsNumberToString(0.000001), "0.000001");
  EXPECT_EQ(JsNumberToString(1.25e-7), "1.25e-7");
  EXPECT_EQ(JsNumberToString(NAN), "NaN");
  EXPECT_EQ(JsNumberToString(-INFINITY), "-Infinity");
  EXPECT_EQ(JsNumberToString(std::numeric_limits<double>::max()),
            "1.7976931348623157e+308");
}

TEST(Js, Utf16) {
  const std::string text = "หลิงหลิง 鄺玲玲 😀";
  EXPECT_EQ(Utf16ToUtf8(Utf8ToUtf16(text)), text);
  EXPECT_EQ(Utf8ToUtf16("😀").size(), 2);
  EXPECT_EQ(Utf8ToUtf16("a\xFF\xC3"), u"a\xFFFD\xFFFD");
  // By code unit, an emoji is lower than U+FF5E; by code point it is higher.
  EXPECT_LT(CompareUtf16("😀", "～"), 0);
}

TEST(Js, DateTimes) {
  EXPECT_EQ(ParseIsoDateTime("1970-01-01"), 0);
  EXPECT_EQ(ParseIsoDateTime("2021-05-05T10:00:00+02:00"), 1620201600);
  EXPECT_EQ(ParseIsoDateTime(" 2021-05-05t08:00z "), 1620201600);
  EXPECT_EQ(ParseIsoDateTime("2021-05-05T10:00:00.Z"), std::nullopt);
  EXPECT_EQ(ParseIsoDateTime("2021-05-05Z"), std::nullopt);
  EXPECT_EQ(FormatIsoDateTime(-1), "1969-12-31T23:59:59Z");
  EXPECT_EQ(FormatIsoDateTime(951782400), "2000-02-29T00:00:00Z");
}

TEST(Hash, Sha256) {
  EXPECT_EQ(Sha256Hex(""),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(Sha256Hex("only:0"),
            "03a55f20ac287349c236160cf813e321e0084e7c2cdef7cabf43374a85a971a8");
  // Longer than one block.
  EXPECT_EQ(Sha256Hex("0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d:12|"
                      "a0000000-0000-4000-8000-000000000000:1|"
                      "f3c1a2b4-1d2e-4c5b-9a8b-7c6d5e4f3a2b:3"),
            "ffef4b48076b58be67b0abe8baa76b13915242208613701a2d3a8328e3eb4ef1");
}

TEST(Sse, ReadsEventsInAnyPieces) {
  const std::string stream =
      "\xEF\xBB\xBF: a comment\r\nevent: features\r\ndata: [1,\r\ndata:2]\r\n"
      "id: 7\r\n\r\nretry: 1500\rretry: soon\revent:bye\r\r\n"
      "event: cut\ndata: off";
  for (size_t size = 1; size <= stream.size(); ++size) {
    std::vector<SseEvent> events;
    std::vector<int64_t> retries;
    SseParser parser(
        [&events](const SseEvent& event) {
          events.push_back(event);
          return true;
        },
        [&retries](auto delay) { retries.push_back(delay.count()); });
    for (size_t i = 0; i < stream.size(); i += size) {
      ASSERT_TRUE(parser.Feed(std::string_view(stream).substr(i, size)));
    }
    ASSERT_EQ(events.size(), 2) << size;
    EXPECT_EQ(events[0].name, "features");
    EXPECT_EQ(events[0].data, "[1,\n2]");
    EXPECT_EQ(events[0].id, "7");
    EXPECT_EQ(events[1].name, "bye");
    EXPECT_FALSE(events[1].id);
    EXPECT_EQ(retries, std::vector<int64_t>{1500});
  }
}

}  // namespace
}  // namespace featurehub::internal
