// Pins reportId(), appendReportId() and parseChatPart() in
// src/gps/QzssReportId.h. All gateways must give the same alert the same
// number, including when the satellite designation changes. Losing the field
// mask or accepting a truncated final ID would let the same report through
// twice or cancel the wrong report. The suffix must also fit an exact-size
// buffer and render the full ID on builds with a minimal printf.

#include "TestUtil.h"
#include "gps/QzssReportId.h"
#include <cstdlib>

using QzssDcr::ChatPart;
using QzssDcr::parseChatPart;
using QzssDcr::reportId;

void test_mt43_hash_ignores_framing_and_keeps_alert_fields()
{
    uint8_t frame[32] = {};
    frame[1] = 43 << 2;
    frame[3] = 0xa5;
    frame[27] = 0x50;
    const uint64_t id = reportId(frame);
    TEST_ASSERT_TRUE(id == 0x1b9956addbe6ULL);
    frame[0] = 0x9a;
    frame[27] |= 0x0f;
    frame[31] = 0xc0;
    TEST_ASSERT_TRUE(id == reportId(frame));
    frame[1] ^= 1;
    TEST_ASSERT_TRUE(id != reportId(frame));
}

void test_mt44_hash_ignores_satellite_designation()
{
    uint8_t frame[32] = {};
    frame[1] = 44 << 2;
    frame[3] = 0xa5;
    frame[27] = 0x50;
    const uint64_t id = reportId(frame);
    TEST_ASSERT_TRUE(id == 0x4eaf6e09e6d0ULL);
    frame[1] |= 0x03;
    frame[2] = 0xff;
    TEST_ASSERT_TRUE(id == reportId(frame));
    frame[3] ^= 0x40;
    TEST_ASSERT_TRUE(id != reportId(frame));
}

void test_parses_split_headers_and_requires_id_on_last_part()
{
    ChatPart first;
    TEST_ASSERT_TRUE(parseChatPart("DCR (1/3) warning\ntext", 16, first));
    TEST_ASSERT_EQUAL_UINT8(1, first.number);
    TEST_ASSERT_EQUAL_UINT8(3, first.total);
    TEST_ASSERT_FALSE(first.hasId);

    ChatPart last;
    TEST_ASSERT_TRUE(parseChatPart("DCR (3/3)\ntext [QZSS ID=0000A27C16B0]", 16, last));
    TEST_ASSERT_EQUAL_UINT8(3, last.number);
    TEST_ASSERT_TRUE(last.hasId);
    TEST_ASSERT_TRUE(last.id == 0x0000a27c16b0ULL);

    ChatPart incomplete;
    TEST_ASSERT_FALSE(parseChatPart("DCX (3/3)\ntext [QZSS ID=0000A27C16B]", 16, incomplete));
}

void test_parses_unsplit_report_id_and_rejects_bad_part_index()
{
    ChatPart single;
    TEST_ASSERT_TRUE(parseChatPart("DCX alert\ntext [QZSS ID=000000000000]", 16, single));
    TEST_ASSERT_TRUE(single.hasId);
    TEST_ASSERT_TRUE(single.id == 0);
    ChatPart invalid;
    TEST_ASSERT_FALSE(parseChatPart("DCX (4/3)\ntext", 16, invalid));
}

void test_appends_twelve_hex_digits_with_exact_capacity()
{
    char text[sizeof("DCX\nalert") + QzssDcr::REPORT_ID_SUFFIX_SIZE] = "DCX\nalert";
    uint16_t length = sizeof("DCX\nalert") - 1;
    TEST_ASSERT_FALSE(QzssDcr::appendReportId(text, sizeof(text) - 1, length, 0x0123456789abULL));
    TEST_ASSERT_EQUAL_STRING("DCX\nalert", text);

    TEST_ASSERT_TRUE(QzssDcr::appendReportId(text, sizeof(text), length, 0x0123456789abULL));
    TEST_ASSERT_EQUAL_STRING("DCX\nalert [QZSS ID=0123456789AB]", text);
    TEST_ASSERT_EQUAL_UINT(sizeof(text) - 1, length);
    ChatPart part;
    TEST_ASSERT_TRUE(parseChatPart(text, 16, part));
    TEST_ASSERT_TRUE(part.id == 0x0123456789abULL);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_mt43_hash_ignores_framing_and_keeps_alert_fields);
    RUN_TEST(test_mt44_hash_ignores_satellite_designation);
    RUN_TEST(test_parses_split_headers_and_requires_id_on_last_part);
    RUN_TEST(test_parses_unsplit_report_id_and_rejects_bad_part_index);
    RUN_TEST(test_appends_twelve_hex_digits_with_exact_capacity);
    std::exit(UNITY_END());
}

void loop() {}
