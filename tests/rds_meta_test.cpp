// rds_meta_test.cpp: now-playing parsing, flags, the preview and the RT+ tags, without hardware or a running engine.
// Run from the repository root. Build (JMPX_SRC = any libJMPX tree, patched or not; Mpx is stubbed here):
//   g++ -std=c++14 -fPIC -w -DREAL_FASTFIR -Dkiss_fft_scalar=double -Isrc -I$JMPX_SRC/libJMPX -I$JMPX_SRC/kiss_fft130 -I$JMPX_SRC/rtaudio-4.1.2 \
//       -I$JMPX_SRC/rtaudio-4.1.2/include -I$JMPX_SRC/libopus-1.2-alpha/include $(pkg-config --cflags Qt5Core Qt5Network) \
//       tests/rds_meta_test.cpp src/rds_text.cpp $(pkg-config --libs Qt5Core Qt5Network) -o /tmp/rds_meta_test && /tmp/rds_meta_test
#include "rds_text.h"
#include "mpx.h"
#include <QJsonArray>
#include <cstdio>
// The parts of Mpx that rds_text.cpp calls; the real ones need the sound-less JMPX encoder.
void Mpx::setRT(const QString &) {} void Mpx::setCT(bool) {} void Mpx::setPS(const QString &) {}
void Mpx::setRtPlusTags(bool, int, int, int, int, int, int) {} bool Mpx::rtPlusSupported() { return true; }
bool Mpx::psPending() const { return false; }
static int fails = 0;
static void check(bool ok, const char *what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) fails++; }
static bool has(const RdsMeta &m, const char *f) { return m.flags.contains(f); }
int main() {
    Config c; c.rtFormat = "{artist} - {title}"; c.rt = "Station default text";
    ParseRules r;
    printf("plain text\n");
    { RdsMeta m = RdsText::parse("Daft Punk - One More Time\n", r);
      check(m.artist == "Daft Punk" && m.title == "One More Time" && m.flags.isEmpty(), "Artist - Title is split"); }
    { RdsMeta m = RdsText::parse("AC-DC - Back In Black", r);
      check(m.artist == "AC-DC" && m.title == "Back In Black", "a hyphen inside a name does not split it (space needed each side)"); }
    { RdsMeta m = RdsText::parse("Jean-Michel Jarre - Oxygene - Part 4", r);
      check(m.artist == "Jean-Michel Jarre" && m.title == "Oxygene - Part 4", "splits at the first separator only"); }
    { RdsMeta m = RdsText::parse("Just A Title", r);
      check(m.title == "Just A Title" && has(m, "no_separator") && has(m, "missing_artist"), "no separator: whole text is the title, flagged"); }
    { RdsMeta m = RdsText::parse("", r); check(has(m, "empty"), "empty text is flagged"); }
    { RdsMeta m = RdsText::parse(QString("Bad \xEF\xBF\xBD text").toUtf8(), r); check(has(m, "bad_characters"), "a broken character is flagged"); }
    printf("rules\n");
    { ParseRules q; q.order = "title_artist"; RdsMeta m = RdsText::parse("One More Time - Daft Punk", q);
      check(m.artist == "Daft Punk" && m.title == "One More Time", "title_artist order"); }
    { ParseRules q; q.separator = "|"; RdsMeta m = RdsText::parse("Daft Punk | One More Time", q);
      check(m.artist == "Daft Punk" && m.title == "One More Time", "another separator"); }
    { ParseRules q; q.regex = "^(?<artist>[^:]+):\\s*(?<title>.+)$"; RdsMeta m = RdsText::parse("Daft Punk: One More Time", q);
      check(m.artist == "Daft Punk" && m.title == "One More Time" && m.flags.isEmpty(), "regex with named groups"); 
      RdsMeta n = RdsText::parse("no colon here", q); check(has(n, "regex_no_match") && n.title == "no colon here", "regex that does not match is flagged"); }
    { ParseRules q; q.nonMusic = "^(news|weather|jingle|ad break)\\b"; RdsMeta m = RdsText::parse("News at six - the headlines", q);
      check(m.nonMusic && has(m, "non_music") && RdsText::formatMeta(m, "{artist} - {title}").isEmpty(), "non-music: flagged and yields no RT (the default is shown)"); 
      check(!RdsText::parse("Newsboys - Shine", q).nonMusic, "a band called Newsboys is not news (the pattern ends at a word boundary)"); }
    printf("AzuraCast JSON\n");
    { RdsMeta m = RdsText::parse("{\"now_playing\":{\"song\":{\"artist\":\"Daft Punk\",\"title\":\"One More Time\",\"album\":\"Discovery\",\"text\":\"\"}},\"live\":{\"is_live\":false}}", r);
      check(m.artist == "Daft Punk" && m.title == "One More Time" && m.album == "Discovery", "fields come straight from the JSON"); 
      check(RdsText::formatMeta(m, "{artist} - {title}") == "Daft Punk - One More Time", "formatted with the template"); }
    { RdsMeta m = RdsText::parse("{\"now_playing\":{\"song\":{\"artist\":\"\",\"title\":\"Only Title\"}}}", r);
      check(has(m, "missing_artist") && RdsText::formatMeta(m, "{artist} - {title}") == "Only Title", "missing artist: flagged, no 'Artist - ' stub"); }
    check(RdsText::format("Daft Punk - One More Time", "{title} / {artist}") == "One More Time / Daft Punk", "the old format() still works");
    printf("RT+ tags\n");
    { RdsMeta m = RdsText::parse("Daft Punk - One More Time", r);
      const QString rt = "Daft Punk - One More Time"; const auto t = RdsText::rtPlusTags(rt, m);
      check(t.size() == 2, "artist and title are both found");
      check(t[0].type == 1 && t[0].start == 12 && t[0].length == 13 && t[1].type == 4 && t[1].start == 0 && t[1].length == 9, "longer tag first: title 12+13, artist 0+9");
      check(rt.mid(t[0].start, t[0].length) == "One More Time" && rt.mid(t[1].start, t[1].length) == "Daft Punk", "they cut the right words out"); }
    { RdsMeta m = RdsText::parse("Daft Punk - One More Time", r);
      const auto t = RdsText::rtPlusTags("NOW: One More Time by Daft Punk", m);
      check(t.size() == 2, "any template works: the words are searched for, not assumed"); }
    { RdsMeta m = RdsText::parse("An Artist With A Very Long Name Indeed Here - An Even Longer Song Title That Goes On And On", r);
      const QString rt = RdsText::toRds("An Artist With A Very Long Name Indeed Here - An Even Longer Song Title That Goes On And On", 64);
      const auto t = RdsText::rtPlusTags(rt, m);
      check(t.size() <= 1 || t[1].length <= 32, "a text cut at 64 characters loses the tag it no longer holds"); }
    printf("preview (what the web UI shows)\n");
    { QJsonObject req{{"text", "Daft Punk - One More Time"}}; const QJsonObject p = RdsText::preview(c, req);
      check(p["artist"] == "Daft Punk" && p["rt"] == "Daft Punk - One More Time" && p["rt_plus"].toArray().size() == 2 && !p["too_long"].toBool(), "artist, RT and RT+ tags"); }
    { QJsonObject req{{"text", "Some Very Long Artist Name That Fills Space - A Title That Pushes The Whole Thing Over The Limit Of Sixty Four"}}; const QJsonObject p = RdsText::preview(c, req);
      check(p["too_long"].toBool() && p["rt"].toString().size() <= 64, "too long: flagged and the RT is cut at 64"); }
    { QJsonObject req{{"text", "Weather - rain later"}, {"non_music", "^weather"}}; const QJsonObject p = RdsText::preview(c, req);
      check(p["non_music"].toBool() && p["rt"] == "Station default text" && p["rt_plus"].toArray().isEmpty(), "non-music preview shows the default text and no tags"); }
    { QJsonObject req{{"text", "x - y"}, {"regex", "(unclosed"}}; check(RdsText::preview(c, req).contains("error"), "a broken regex is reported, not crashed on"); }
    printf(fails ? "FAILED: %d\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}
