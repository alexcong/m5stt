#include <unity.h>
#include "text_normalizer.h"

void setUp(void) {}
void tearDown(void) {}

void test_curly_quotes_and_apostrophes() {
    std::string in = "\xE2\x80\x9C" "Hello,\xE2\x80\x9D she said \xE2\x80\x94 it\xE2\x80\x99s \xE2\x80\x98" "fine\xE2\x80\x99.";
    std::string out = TextNormalizer::normalizeForHid(in);
    TEST_ASSERT_EQUAL_STRING("\"Hello,\" she said - it's 'fine'.", out.c_str());
}

void test_dashes_ellipsis_nbsp() {
    std::string in = "ESP32\xE2\x80\x93S3\xC2\xA0" "and\xE2\x80\xA6" "CUDA\xE2\x80\x94ready";
    std::string out = TextNormalizer::normalizeForHid(in);
    TEST_ASSERT_EQUAL_STRING("ESP32-S3 and...CUDA-ready", out.c_str());
}

void test_preserves_paragraphs_and_trims_edges() {
    std::string in = "  \nLine 1.\r\n\r\nLine 2.\n  ";
    std::string out = TextNormalizer::normalizeForHid(in);
    TEST_ASSERT_EQUAL_STRING("Line 1.\n\nLine 2.", out.c_str());
}

void test_fullwidth_ascii_digits_and_cjk_brackets() {
    // Full-width "Python", "123", comma, "MATLAB", period, corner quotes 「」 and 【】
    std::string in = "\xEF\xBB\xBF\xEF\xBC\x91\xEF\xBC\x92\xEF\xBC\x93"
                     " \xE3\x80\x8C" "Python\xE3\x80\x8D\xEF\xBC\x8C"
                     "\xE3\x80\x90" "MATLAB\xE3\x80\x91\xE2\x80\x8B\xE3\x80\x82";
    std::string out = TextNormalizer::normalizeForHid(in);
    TEST_ASSERT_EQUAL_STRING("123 \"Python\",[MATLAB].", out.c_str());
}

void test_emoji_invalid_utf8_and_empty() {
    TEST_ASSERT_EQUAL_STRING("", TextNormalizer::normalizeForHid("").c_str());
    TEST_ASSERT_EQUAL_STRING("", TextNormalizer::normalizeForHid("   \n\t  ").c_str());
    // 4-byte emoji + invalid 0xFF byte stripped cleanly
    std::string in = "Hi \xF0\x9F\x98\x80\xFF world\t!";
    TEST_ASSERT_EQUAL_STRING("Hi  world !", TextNormalizer::normalizeForHid(in).c_str());
}

void test_hash_text() {
    uint64_t h1 = TextNormalizer::hashText("hello");
    uint64_t h2 = TextNormalizer::hashText("hello");
    uint64_t h3 = TextNormalizer::hashText("world");
    TEST_ASSERT_EQUAL_UINT64(h1, h2);
    TEST_ASSERT_TRUE(h1 != h3);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_curly_quotes_and_apostrophes);
    RUN_TEST(test_dashes_ellipsis_nbsp);
    RUN_TEST(test_preserves_paragraphs_and_trims_edges);
    RUN_TEST(test_fullwidth_ascii_digits_and_cjk_brackets);
    RUN_TEST(test_emoji_invalid_utf8_and_empty);
    RUN_TEST(test_hash_text);
    return UNITY_END();
}
