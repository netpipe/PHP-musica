// test_synth.cpp - the FluidLite engine (synth.h) without a sound card: render audio and measure it
//   test_synth <small.sf2> [<general-midi.sf2/.sf3>]
#include "../synth.h"
#include <QCoreApplication>
#include <QDir>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>
static int P = 0, F = 0;
static void ok(const char *n, bool c, const QString &i = QString()) { printf("%s %s%s\n", c ? "PASS" : "FAIL", n, c || i.isEmpty() ? "" : qPrintable("  [" + i + "]")); c ? P++ : F++; }
static std::vector<qint16> render(FluidSynthDevice &d, double ms)
{
    std::vector<qint16> b((size_t)(d.sampleRate() * ms / 1000.0) * 2);
    d.render(b.data(), (int)b.size() / 2);
    return b;
}
static double rms(const std::vector<qint16> &b, size_t from = 0, size_t to = 0)
{
    if (!to || to > b.size()) to = b.size();
    double s = 0; for (size_t i = from; i < to; i++) s += (double)b[i] * b[i];
    return to > from ? std::sqrt(s / (to - from)) : 0;
}
[[maybe_unused]] static double zeroCrossingsPerSec(const std::vector<qint16> &b, int rate)   // left channel
{
    int z = 0; for (size_t i = 2; i < b.size(); i += 2) if ((b[i] >= 0) != (b[i - 2] >= 0)) z++;
    return z / (b.size() / 2.0 / rate);
}
// strongest frequency between 150 and 1500 Hz (Goertzel scan, 1 Hz steps), left channel
static double pitchHz(const std::vector<qint16> &b, int rate)
{
    size_t n = b.size() / 2; double best = 0, bestF = 0;
    for (double f = 150; f <= 1500; f += 1) {
        double w = 2 * M_PI * f / rate, c = 2 * std::cos(w), s1 = 0, s2 = 0;
        for (size_t i = 0; i < n; i++) { double s0 = b[2 * i] * (0.5 - 0.5 * std::cos(2 * M_PI * i / n)) + c * s1 - s2; s2 = s1; s1 = s0; }
        double pw = s1 * s1 + s2 * s2 - c * s1 * s2;
        if (pw > best) { best = pw; bestF = f; }
    }
    return bestF;
}
static void note(FluidSynthDevice &d, int st, int n, int v) { unsigned char m[3] = {(unsigned char)st, (unsigned char)n, (unsigned char)v}; d.midi(m, 3); }
static void prog(FluidSynthDevice &d, int ch, int p) { unsigned char m[2] = {(unsigned char)(0xC0 | ch), (unsigned char)p}; d.midi(m, 2); }
int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    QCoreApplication app(argc, argv);
    if (argc < 2) { printf("usage: test_synth small.sf2 [gm.sf3]\n"); return 2; }
    QString small = argv[1], gm = argc > 2 ? argv[2] : QString();
    QString err;
    {   // no SoundFont loaded: simple built-in tones instead of silence
        FluidSynthDevice d(44100);
        ok("no SoundFont: reports simple tones", d.usingSimpleTones());
        ok("no SoundFont: silence before any note", rms(render(d, 200)) == 0);
        note(d, 0x90, 69, 110);
        std::vector<qint16> first = render(d, 10);
        ok("no SoundFont: a note sounds in the first 10 ms block", rms(first) > 100, QString::number(rms(first)));
        std::vector<qint16> a4 = render(d, 500);
        double hz = pitchHz(a4, d.sampleRate());
        ok("no SoundFont: A4 plays at 440 Hz", std::fabs(hz - 440) < 3, QString::number(hz));
        unsigned char bend[3] = {0xE0, 0x7F, 0x7F}; d.midi(bend, 3);
        double hz2 = pitchHz(render(d, 400), d.sampleRate());
        ok("no SoundFont: pitch bend +2 semitones", std::fabs(hz2 / hz - 1.1225) < 0.01, QString::number(hz2));
        unsigned char ctr[3] = {0xE0, 0x00, 0x40}; d.midi(ctr, 3);
        note(d, 0x80, 69, 0);
        std::vector<qint16> tail = render(d, 1000);
        ok("no SoundFont: note-off fades out (last 0.5 s silent)", rms(tail, tail.size() / 2) < 2, QString::number(rms(tail, tail.size() / 2)));
        prog(d, 1, 16);                                       // organ = square, channel 1 stays piano = triangle
        note(d, 0x90, 60, 100); note(d, 0x91, 60, 100);
        std::vector<qint16> both = render(d, 200);
        note(d, 0x80, 60, 0); note(d, 0x81, 60, 0); render(d, 1000);
        note(d, 0x90, 60, 100); std::vector<qint16> pianoOnly = render(d, 200); note(d, 0x80, 60, 0); render(d, 1000);
        double diff = 0; for (size_t i = 0; i < both.size(); i++) diff += std::pow(both[i] - pianoOnly[i], 2);
        ok("no SoundFont: instruments sound different per player (organ added changes the sound)", std::sqrt(diff / both.size()) > 100);
        note(d, 0x99, 36, 120);
        ok("no SoundFont: drums on channel 10 (noise burst)", rms(render(d, 100)) > 100);
        render(d, 1000);
        note(d, 0x90, 64, 100); render(d, 50); d.allNotesOff();
        ok("no SoundFont: all notes off = silence", rms(render(d, 100)) == 0);
        ok("loading a SoundFont switches to it", d.loadSoundFont(small, &err) && !d.usingSimpleTones(), err);
        note(d, 0x90, 60, 110);
        ok("... and it plays", rms(render(d, 200)) > 100);
        note(d, 0x80, 60, 0); render(d, 3000);
        d.unloadSoundFont();
        note(d, 0x90, 69, 110);
        std::vector<qint16> back = render(d, 300);
        ok("clearing the SoundFont goes back to the simple tones (A4 at 440 Hz again)", d.usingSimpleTones() && std::fabs(pitchHz(back, d.sampleRate()) - 440) < 3);
        // clearing while a big SoundFont is still loading in the background must not hang
        if (!gm.isEmpty()) {
            std::atomic<bool> loaded{false};
            d.loadSoundFontAsync(gm, [&](bool, QString, int) { loaded = true; });
            auto t0 = std::chrono::steady_clock::now();
            d.unloadSoundFont();
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            ok("clearing during a background load waits for it and finishes (no hang)", loaded && d.usingSimpleTones(), QString("%1 ms").arg(ms));
        }
    }
    {
        FluidSynthDevice d(44100);
        ok("missing file refused with a message", !d.loadSoundFont("/no/such.sf2", &err) && err.contains("not found"), err);
        QFile junk(QDir::tempPath() + "/musica-junk.sf2"); junk.open(QIODevice::WriteOnly); junk.write("RIFF1234nope, not a soundfont"); junk.close();
        ok("a file that is not a SoundFont refused", !d.loadSoundFont(junk.fileName(), &err), err);
        junk.remove();
        ok("small SoundFont loads", d.loadSoundFont(small, &err), err);
        printf("     (it has %d instrument(s))\n", d.programsInSoundFont());
        double quiet = rms(render(d, 200));
        ok("silence before any note (only the +-1 dither of 16-bit output)", quiet < 2, QString::number(quiet));
        note(d, 0x90, 60, 110);
        std::vector<qint16> a = render(d, 10);
        ok("a note sounds in the very first 10 ms block after it arrives", rms(a) > 100, QString::number(rms(a)));
        render(d, 500);
        note(d, 0x80, 60, 0);
        std::vector<qint16> tail = render(d, 4000);
        ok("after note-off it fades out (last 0.5 s near silent)", rms(tail, tail.size() * 7 / 8) < 20, QString::number(rms(tail, tail.size() * 7 / 8)));
        // program the font does not have: with the fallback it still sounds
        prog(d, 0, 33);
        note(d, 0x90, 60, 110);
        double withFallback = rms(render(d, 300));
        note(d, 0x80, 60, 0); render(d, 3000);
        ok("an instrument missing from the SoundFont still sounds (fallback), not silence", withFallback > 100, QString::number(withFallback));
        ok("with a 1-instrument SoundFont every program maps to that instrument", d.mappedProgram(33) == 0 && d.mappedProgram(127) == 0);
    }
    if (!gm.isEmpty()) {
        // switching SoundFont while playing: rendering must not wait for the load, and instruments stay set
        FluidSynthDevice d(44100);
        d.loadSoundFont(small);
        prog(d, 1, 33);
        std::atomic<bool> run{true}; double worst = 0; long calls = 0;
        std::thread audio([&] { std::vector<qint16> b(512);
            while (run) { auto t0 = std::chrono::steady_clock::now(); d.render(b.data(), 256);
                worst = std::max(worst, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count()); calls++; } });
        auto t0 = std::chrono::steady_clock::now();
        bool loaded = d.loadSoundFont(gm, &err);
        double loadMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        run = false; audio.join();
        printf("     loading the big SoundFont took %.0f ms; meanwhile %ld render calls, slowest %.2f ms\n", loadMs, calls, worst);
        ok("while a big SoundFont loads, playing never waits for it (slowest render call < 20 ms)", loaded && worst < 20 && calls > 100, QString("%1 ms").arg(worst));
        note(d, 0x91, 45, 100); std::vector<qint16> kept = render(d, 300);
        FluidSynthDevice fresh(44100); fresh.loadSoundFont(gm); prog(fresh, 1, 33);
        note(fresh, 0x91, 45, 100); std::vector<qint16> ref = render(fresh, 300);
        double dk = 0; for (size_t i = 0; i < kept.size(); i++) dk += std::pow(kept[i] - ref[i], 2); dk = std::sqrt(dk / kept.size());
        FluidSynthDevice piano(44100); piano.loadSoundFont(gm);       // control: the same note as piano
        note(piano, 0x91, 45, 100); std::vector<qint16> pv = render(piano, 300);
        double dp = 0; for (size_t i = 0; i < kept.size(); i++) dp += std::pow(kept[i] - pv[i], 2); dp = std::sqrt(dp / kept.size());
        ok("after switching SoundFont, channel 2 still plays its bass (same audio as a fresh bass, only dither differs)",
           dk < 3 && rms(kept) > 100, QString("diff to bass %1, level %2").arg(dk).arg(rms(kept)));
        ok("control: compared with piano the same note differs a lot", dp > 100, QString::number(dp));
    }
    if (!gm.isEmpty()) {
        FluidSynthDevice d(44100);
        ok("General MIDI SoundFont (.sf3, compressed) loads", d.loadSoundFont(gm, &err), err);
        printf("     (it has %d instruments in bank 0)\n", d.programsInSoundFont());
        bool same = true; for (int p = 0; p < 128; p++) same = same && d.mappedProgram(p) == p;
        ok("with a full General MIDI SoundFont every program is its own instrument (no substitution)", same);
        prog(d, 0, 0); prog(d, 1, 33);
        note(d, 0x90, 48, 100); std::vector<qint16> piano = render(d, 400); note(d, 0x80, 48, 0); render(d, 2500);
        note(d, 0x91, 48, 100); std::vector<qint16> bass = render(d, 400); note(d, 0x81, 48, 0); render(d, 2500);
        double diff = 0; for (size_t i = 0; i < piano.size(); i++) diff += std::pow(piano[i] - bass[i], 2);
        diff = std::sqrt(diff / piano.size());
        ok("piano (0) and bass (33) on two channels sound different", rms(piano) > 100 && rms(bass) > 100 && diff > 0.5 * std::min(rms(piano), rms(bass)),
           QString("piano %1 bass %2 diff %3").arg(rms(piano)).arg(rms(bass)).arg(diff));
        note(d, 0x99, 36, 120);
        std::vector<qint16> kick = render(d, 300);
        ok("drums on channel 10 (kick drum)", rms(kick) > 100, QString::number(rms(kick)));
        render(d, 2000);
        prog(d, 2, 73);                                  // flute: close to a sine, pitch easy to count
        note(d, 0x92, 69, 100); render(d, 300);
        std::vector<qint16> straight = render(d, 500);
        double z0 = pitchHz(straight, d.sampleRate());
        unsigned char bend[3] = {0xE2, 0x7F, 0x7F}; d.midi(bend, 3);   // full bend up (+2 semitones)
        render(d, 100);
        double z1 = pitchHz(render(d, 500), d.sampleRate());
        ok("A4 flute plays at ~440 Hz", std::fabs(z0 - 440) < 6, QString::number(z0));
        ok("full pitch bend up = +2 semitones (x1.122)", std::fabs(z1 / z0 - 1.1225) < 0.01, QString("%1 -> %2 Hz, x%3").arg(z0).arg(z1).arg(z1 / z0));
        d.allNotesOff();
        std::vector<qint16> after = render(d, 400);
        double playing = rms(straight), tail = rms(after, (size_t)(d.sampleRate() * 0.1) * 2);
        ok("all notes off: sound drops at once (only the reverb tail is left, < 10%)", tail < 0.1 * playing, QString("%1 vs %2").arg(tail).arg(playing));
        d.setSampleRate(48000);
        note(d, 0x90, 60, 100);
        ok("switching to 48000 Hz keeps the SoundFont and plays", d.sampleRate() == 48000 && rms(render(d, 200)) > 100);
        d.allNotesOff(); render(d, 500);
        // CPU: 32 notes at once for 10 seconds of audio
        for (int i = 0; i < 32; i++) note(d, 0x90 | (i % 8), 40 + i, 90);
        auto t0 = std::chrono::steady_clock::now();
        render(d, 10000);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        printf("     32 notes, 10 s of audio rendered in %.0f ms = %.0fx faster than real time\n", ms, 10000 / ms);
        ok("fast enough for live playing (more than 5x real time with 32 notes)", 10000 / ms > 5, QString::number(10000 / ms));
        d.allNotesOff();
        // two threads: the audio thread renders while the timing thread sends notes
        std::atomic<bool> run{true}; long blocks = 0;
        std::thread audio([&] { std::vector<qint16> b(512); while (run) { d.render(b.data(), 256); blocks++; } });
        for (int i = 0; i < 20000; i++) note(d, (i & 1 ? 0x80 : 0x90) | (i % 16), 30 + i % 60, 90);
        run = false; audio.join();
        ok("20000 notes sent while another thread renders: no crash, both progressed", blocks > 0, QString::number(blocks));
    }
    printf("\n%d passed, %d failed\n", P, F);
    return F ? 1 : 0;
}
