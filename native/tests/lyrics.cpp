#include "shell/lyrics.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace atrium;

namespace {

using Kind = LyricLine::Kind;

TEST(LyricsTest, WordTimedFormatsKeepEachWordsTimes)
{
    const auto yrc = ParseYrc(L"[1000,900](1000,400,0)Hello (1400,500,0)world\n");
    ASSERT_EQ(yrc.size(), 1u);
    EXPECT_EQ(yrc[0].startMs, 1000);
    EXPECT_EQ(yrc[0].endMs, 1900);
    ASSERT_EQ(yrc[0].words.size(), 2u);
    EXPECT_EQ(yrc[0].words[1].startMs, 1400);
    EXPECT_EQ(yrc[0].words[1].endMs, 1900);
    EXPECT_EQ(yrc[0].Text(), L"Hello world");

    const auto krc = ParseKrc(L"[1000,900]<0,400,0>Hello <400,500,0>world\n"); // its words count from the line
    ASSERT_EQ(krc.size(), 1u);
    ASSERT_EQ(krc[0].words.size(), 2u);
    EXPECT_EQ(krc[0].words[1].startMs, 1400);
}

TEST(LyricsTest, LineTimedFormatRepeatsALineAtEachOfItsTimes)
{
    const auto lines = ParseLrc(L"[ti:Song]\n[00:12.50][01:02.000]Again\n[00:20.00]Between\n");
    ASSERT_EQ(lines.size(), 3u);
    EXPECT_EQ(lines[0].startMs, 12500);
    EXPECT_EQ(lines[1].Text(), L"Between");
    EXPECT_EQ(lines[2].startMs, 62000);
    EXPECT_EQ(lines[2].Text(), L"Again");
}

TEST(LyricsTest, SupplementaryCharactersStayWholeWhenSplittingWords)
{
    const auto lines = ParseLrc(L"[00:01.50]A\U0001F3B5\U00020BB7\n");
    ASSERT_EQ(lines.size(), 1u);
    ASSERT_EQ(lines.front().words.size(), 3u);
    EXPECT_EQ(lines.front().words[1].text, L"\U0001F3B5");
    EXPECT_EQ(lines.front().words[2].text, L"\U00020BB7");
}

TEST(LyricsTest, CreditsAloneDoNotPreventTryingAnotherSource)
{
    const auto lines = ParseLrc(L"[00:00.00]Song - Singer\n[00:01.00]Composer: Someone\n");
    EXPECT_TRUE(ArrangeLyrics(lines, {L"Song", L"Singer", L"", 60000}).empty());
}

TEST(LyricsTest, ArrangingDropsCreditsAndAddsTheTitleAndInterludes)
{
    const auto line = [](int start, int end, const wchar_t* text) { return LyricLine{Kind::Sung, start, end, {{start, end, text}}, {}}; };
    const LyricsQuery query{L"Song", L"Singer", L"", 120000};
    const auto shown = ArrangeLyrics({line(0, 900, L"\u4f5c\u8bcd\uff1aSomeone"), line(20000, 22000, L"First "), line(60000, 62000, L"Second")}, query);
    ASSERT_GE(shown.size(), 5u);
    EXPECT_EQ(shown[0].kind, Kind::Title);
    EXPECT_EQ(shown[0].Text(), L"Song - Singer");
    EXPECT_EQ(shown[1].kind, Kind::Rest) << "a long opening";
    EXPECT_EQ(shown[2].Text(), L"First") << "nothing trails the last word";
    EXPECT_EQ(shown[3].kind, Kind::Rest) << "an interlude";
    EXPECT_EQ(shown[4].Text(), L"Second");
    EXPECT_EQ(shown.back().kind, Kind::Title) << "the track goes on after the last line";
}

TEST(LyricsTest, InflatesAStreamAndRefusesABrokenOne)
{
    const std::vector<uint8_t> stream{0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8, 0x40, 0x27, 0x01, 0x68, 0x03, 0x08, 0xb1}; // zlib of the text below
    std::string out;
    EXPECT_TRUE(InflateZlib(stream.data(), stream.size(), out));
    EXPECT_EQ(out, "hello hello hello hello");
    out.clear();
    EXPECT_FALSE(InflateZlib(stream.data(), 6, out));
}

} // namespace
