#include "shell/lyrics.h"
#include "ui/lyric_stage.h"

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

TEST(LyricsTest, OffsetTagShiftsLrcAndKrcTimestamps)
{
    const auto lrcEarlier = ParseLrc(L"[offset:+500]\n[00:00.30]Intro\n[00:02.00]Verse\n");
    ASSERT_EQ(lrcEarlier.size(), 2u);
    EXPECT_EQ(lrcEarlier[0].startMs, 0);
    EXPECT_EQ(lrcEarlier[1].startMs, 1500);

    const auto lrcLater = ParseLrc(L"[OFFSET: -300 ]\n[00:02.00]Verse\n");
    ASSERT_EQ(lrcLater.size(), 1u);
    EXPECT_EQ(lrcLater[0].startMs, 2300);

    const auto krcEarlier = ParseKrc(L"\uFEFF[id:$00000000][offset:250]\n[1000,900]<0,400,0>Hello <400,500,0>world\n");
    ASSERT_EQ(krcEarlier.size(), 1u);
    EXPECT_EQ(krcEarlier[0].startMs, 750);
    EXPECT_EQ(krcEarlier[0].endMs, 1650);
    ASSERT_EQ(krcEarlier[0].words.size(), 2u);
    EXPECT_EQ(krcEarlier[0].words[0].startMs, 750);
    EXPECT_EQ(krcEarlier[0].words[0].endMs, 1150);
    EXPECT_EQ(krcEarlier[0].words[1].startMs, 1150);
    EXPECT_EQ(krcEarlier[0].words[1].endMs, 1650);

    const auto krcInvalid = ParseKrc(L"[offset:notanumber]\n[offset:99999999999999]\n[1000,900]<0,400,0>Hi\n");
    ASSERT_EQ(krcInvalid.size(), 1u);
    EXPECT_EQ(krcInvalid[0].startMs, 1000);
}

TEST(LyricsTest, LyricClockDoesNotLagAfterIdleWakeOrPauseResume)
{
    LyricClock clock;
    MediaTimeline playing{.startUs = 0, .endUs = 180'000'000, .anchorPosUs = 10'000'000, .anchorMs = 1000.0, .rate = 1.0, .playing = true};
    clock.Set(playing);

    // First sample snaps directly to timeline position regardless of anchor time.
    EXPECT_NEAR(clock.PositionMs(1000.0), 10'000.0, 1e-3);

    // Waking after 350 ms and 590 ms timer sleeps must not drop elapsed playback time.
    EXPECT_NEAR(clock.PositionMs(1350.0), 10'350.0, 1e-3);
    EXPECT_NEAR(clock.PositionMs(1940.0), 10'940.0, 1e-3);
    EXPECT_NEAR(clock.PositionMs(4940.0), 13'940.0, 1e-3);

    // Small report jitter while playing still smooths instead of jumping immediately.
    MediaTimeline jittered = playing;
    jittered.anchorPosUs = 10'100'000; // +100 ms shift
    clock.Set(jittered);
    const double smoothed = clock.PositionMs(4956.0);
    EXPECT_GT(smoothed, 13'956.0);
    EXPECT_LT(smoothed, 14'056.0);

    // Large seek (> 400 ms) snaps immediately.
    MediaTimeline seeked = playing;
    seeked.anchorPosUs = 50'000'000;
    seeked.anchorMs = 5000.0;
    clock.Set(seeked);
    EXPECT_NEAR(clock.PositionMs(5000.0), 50'000.0, 1e-3);

    // Pause freezes cleanly and resuming after 300 ms does not add pause duration.
    MediaTimeline paused = seeked;
    paused.anchorPosUs = 50'250'000;
    paused.anchorMs = 5250.0;
    paused.playing = false;
    clock.Set(paused);
    EXPECT_NEAR(clock.PositionMs(5250.0), 50'250.0, 1e-3);

    MediaTimeline resumed = paused;
    resumed.anchorMs = 5550.0;
    resumed.playing = true;
    clock.Set(resumed);
    EXPECT_NEAR(clock.PositionMs(5550.0), 50'250.0, 1e-3);
    EXPECT_NEAR(clock.PositionMs(5750.0), 50'450.0, 1e-3);

    // Reset on track switch snaps even when the new track position is within 400 ms.
    MediaTimeline nextTrack{.startUs = 0, .endUs = 120'000'000, .anchorPosUs = 50'600'000, .anchorMs = 5750.0, .rate = 1.0, .playing = true};
    clock.Set(nextTrack);
    clock.Reset();
    EXPECT_NEAR(clock.PositionMs(5750.0), 50'600.0, 1e-3);
}

} // namespace
