// synth.h - FluidLite SoundFont synth playing live through the speakers (Qt Multimedia, pull mode)
//
//   FluidSynthDevice  renders audio on demand; MIDI goes in with midi() from any thread
//   SynthOutput       runs a QAudioOutput on its own thread with a small buffer, so the window being busy
//                     (network, drawing) can never make the sound stutter
#pragma once

#include <QAudioDeviceInfo>
#include <QAudioFormat>
#include <QAudioOutput>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QThread>
#include <QTimer>

#include <atomic>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>

extern "C" {
#include "fluidlite.h"
}

class FluidSynthDevice : public QIODevice {
    // one complete synth; a new one is built (SoundFont loading can take seconds) without holding the lock,
    // then swapped in, so the audio and timing threads never wait for a load
    struct Engine {
        fluid_settings_t *settings = nullptr;
        fluid_synth_t *synth = nullptr;
        int rate = 44100, sfId = -1, programs = 0;
        bool have[128] = {};
        QString path;
        ~Engine()
        {
            if (synth) delete_fluid_synth(synth);
            if (settings) delete_fluid_settings(settings);
        }
        // a program the SoundFont lacks: FluidLite itself would fall back to program 0 (silence if the font has no
        // program 0); this picks one of the same family first (another bass for a bass), else the first one
        int programFor(int p) const
        {
            if (programs == 0 || have[p & 127]) return p & 127;
            int fam = p & ~7;
            for (int i = fam; i < fam + 8; i++) if (have[i]) return i;
            for (int i = 0; i < 128; i++) if (have[i]) return i;
            return p & 127;
        }
    };

public:
    explicit FluidSynthDevice(int sampleRate = 44100, QObject *parent = nullptr) : QIODevice(parent)
    {
        m_e = build(sampleRate, QString(), 0.6f, nullptr);
        for (int c = 0; c < 16; c++) m_chanProg[c] = 0;
    }
    ~FluidSynthDevice() override
    {
        if (m_loader.joinable()) m_loader.join();
        delete m_e;
    }

    // the audio device may want another rate: build a synth for it (with the same SoundFont) and swap it in
    void setSampleRate(int rate)
    {
        if (rate == sampleRate()) return;                 // the usual case: do not wait for a SoundFont load in progress
        std::lock_guard<std::mutex> one(m_loadMu);
        if (rate == sampleRate()) return;
        Engine *e = build(rate, soundFont(), m_gain, nullptr);
        if (!e) e = build(rate, QString(), m_gain, nullptr);
        swapIn(e);
    }
    int sampleRate() const { std::lock_guard<std::mutex> l(m_mu); return m_e->rate; }

    // loads in the calling thread (seconds for a big .sf3) but never blocks playing
    bool loadSoundFont(const QString &path, QString *err = nullptr)
    {
        std::lock_guard<std::mutex> one(m_loadMu);
        Engine *e = build(sampleRate(), path, m_gain, err);
        if (!e) return false;
        swapIn(e);
        return true;
    }
    // same, on a background thread; done(ok, error, instruments) is called on that thread
    void loadSoundFontAsync(const QString &path, std::function<void(bool, QString, int)> done)
    {
        if (m_loader.joinable()) m_loader.join();
        m_loader = std::thread([this, path, done] {
            QString err;
            bool ok = loadSoundFont(path, &err);
            if (done) done(ok, err, programsInSoundFont());
        });
    }
    QString soundFont() const { std::lock_guard<std::mutex> l(m_mu); return m_e->path; }
    int programsInSoundFont() const { std::lock_guard<std::mutex> l(m_mu); return m_e->programs; }
    int mappedProgram(int p) const { std::lock_guard<std::mutex> l(m_mu); return m_e->programFor(p); }

    // one MIDI channel message (thread-safe)
    void midi(const unsigned char *m, int len)
    {
        if (len < 2) return;
        int ch = m[0] & 0x0F, d1 = m[1] & 0x7F, d2 = len > 2 ? (m[2] & 0x7F) : 0;
        std::lock_guard<std::mutex> l(m_mu);
        fluid_synth_t *s = m_e->synth;
        switch (m[0] & 0xF0) {
        case 0x90: if (d2 > 0) { fluid_synth_noteon(s, ch, d1, d2); break; }   // note on with velocity 0 = off
                   /* fall through */
        case 0x80: fluid_synth_noteoff(s, ch, d1); break;
        case 0xA0: fluid_synth_key_pressure(s, ch, d1, d2); break;
        case 0xB0: fluid_synth_cc(s, ch, d1, d2); break;
        case 0xC0: m_chanProg[ch] = d1; fluid_synth_program_change(s, ch, ch == 9 ? d1 : m_e->programFor(d1)); break;
        case 0xD0: fluid_synth_channel_pressure(s, ch, d1); break;
        case 0xE0: fluid_synth_pitch_bend(s, ch, d1 | (d2 << 7)); break;
        default: break;
        }
    }
    void allNotesOff()
    {
        std::lock_guard<std::mutex> l(m_mu);
        for (int c = 0; c < 16; c++) { fluid_synth_cc(m_e->synth, c, 123, 0); fluid_synth_cc(m_e->synth, c, 120, 0); }
    }
    void setGain(float g) { std::lock_guard<std::mutex> l(m_mu); m_gain = g; fluid_synth_set_gain(m_e->synth, g); }

    // stereo 16-bit frames (also used directly by the tests)
    int render(qint16 *out, int frames)
    {
        std::lock_guard<std::mutex> l(m_mu);
        fluid_synth_write_s16(m_e->synth, frames, out, 0, 2, out, 1, 2);
        m_rendered += frames;
        return frames;
    }
    qint64 framesRendered() const { return m_rendered; }

    bool isSequential() const override { return true; }
    qint64 bytesAvailable() const override { return (1 << 16) + QIODevice::bytesAvailable(); }

protected:
    qint64 readData(char *data, qint64 maxlen) override
    {
        int frames = (int)std::min<qint64>(maxlen / 4, 4096);
        if (frames <= 0) return 0;
        return render(reinterpret_cast<qint16 *>(data), frames) * 4;
    }
    qint64 writeData(const char *, qint64) override { return -1; }

private:
    static Engine *build(int rate, const QString &path, float gain, QString *err)
    {
        Engine *e = new Engine;
        e->rate = rate;
        e->settings = new_fluid_settings();
        fluid_settings_setnum(e->settings, "synth.sample-rate", rate);
        fluid_settings_setint(e->settings, "synth.polyphony", 128);
        e->synth = new_fluid_synth(e->settings);
        fluid_synth_set_gain(e->synth, gain);
        if (path.isEmpty()) return e;
        if (!QFileInfo(path).isFile()) { if (err) *err = "SoundFont not found: " + path; delete e; return nullptr; }
        e->sfId = fluid_synth_sfload(e->synth, QFile::encodeName(path).constData(), 1);
        if (e->sfId < 0) { if (err) *err = "not a SoundFont (.sf2/.sf3): " + path; delete e; return nullptr; }
        e->path = path;
        if (fluid_sfont_t *sf = fluid_synth_get_sfont_by_id(e->synth, e->sfId)) {   // which bank-0 programs it has
            fluid_preset_t p;
            sf->iteration_start(sf);
            while (sf->iteration_next(sf, &p))
                if (p.get_banknum(&p) == 0 && p.get_num(&p) >= 0 && p.get_num(&p) < 128) { e->have[p.get_num(&p)] = true; e->programs++; }
        }
        return e;
    }
    void swapIn(Engine *e)
    {
        Engine *old;
        {
            std::lock_guard<std::mutex> l(m_mu);
            for (int c = 0; c < 16; c++)                  // keep every channel's instrument
                if (c != 9) fluid_synth_program_change(e->synth, c, e->programFor(m_chanProg[c]));
            fluid_synth_set_gain(e->synth, m_gain);
            old = m_e; m_e = e;
        }
        delete old;                                       // outside the lock
    }

    mutable std::mutex m_mu;                              // guards m_e (held only for short MIDI / render calls)
    std::mutex m_loadMu;                                  // one load at a time
    Engine *m_e = nullptr;
    int m_chanProg[16];
    float m_gain = 0.6f;
    std::thread m_loader;
    std::atomic<qint64> m_rendered{0};
};

// QAudioOutput on its own thread. start()/stop() may be called from the GUI thread.
class SynthOutput : public QObject {
public:
    explicit SynthOutput(FluidSynthDevice *dev) : m_dev(dev)
    {
        m_thread.setObjectName("audio");
        moveToThread(&m_thread);
        m_thread.start(QThread::TimeCriticalPriority);
    }
    ~SynthOutput() override
    {
        QMetaObject::invokeMethod(this, [this] { stopHere(); }, Qt::BlockingQueuedConnection);
        m_thread.quit();
        m_thread.wait();
    }
    // result(ok, message) is called on the audio thread
    void start(int bufferMs, std::function<void(bool, QString)> result)
    {
        QMetaObject::invokeMethod(this, [this, bufferMs, result] { startHere(bufferMs, result); }, Qt::QueuedConnection);
    }
    void stop() { QMetaObject::invokeMethod(this, [this] { stopHere(); }, Qt::BlockingQueuedConnection); }

private:
    void startHere(int bufferMs, std::function<void(bool, QString)> result)
    {
        stopHere();
        QAudioDeviceInfo info = QAudioDeviceInfo::defaultOutputDevice();
        if (info.isNull()) {                         // e.g. Linux without PulseAudio: Qt has no default, but ALSA devices exist
            const QList<QAudioDeviceInfo> all = QAudioDeviceInfo::availableDevices(QAudio::AudioOutput);
            for (const QAudioDeviceInfo &d : all) if (d.deviceName() == "default") { info = d; break; }
            if (info.isNull() && !all.isEmpty()) info = all.first();
        }
        if (info.isNull()) { result(false, "no audio output device found"); return; }
        QAudioFormat f;
        f.setSampleRate(44100); f.setChannelCount(2); f.setSampleSize(16);
        f.setCodec("audio/pcm"); f.setByteOrder(QAudioFormat::LittleEndian); f.setSampleType(QAudioFormat::SignedInt);
        if (!info.isFormatSupported(f)) {
            QAudioFormat n = info.nearestFormat(f);
            if (n.sampleSize() != 16 || n.channelCount() != 2 || n.sampleType() != QAudioFormat::SignedInt) {
                result(false, "the audio device does not take 16-bit stereo"); return;
            }
            f.setSampleRate(n.sampleRate());
        }
        m_dev->setSampleRate(f.sampleRate());
        if (!m_dev->isOpen()) m_dev->open(QIODevice::ReadOnly);
        m_out = new QAudioOutput(info, f, this);
        int bytes = std::max(256, f.sampleRate() * 4 * bufferMs / 1000);
        m_out->setBufferSize(bytes);
        m_out->start(m_dev);                         // pull mode: Qt asks the synth for audio as it needs it
        if (m_out->error() != QAudio::NoError) {
            QAudio::Error code = m_out->error();
            QString e = code == QAudio::OpenError ? "could not open the sound device \"" + info.deviceName() + "\" (no sound card set up, or another program holds it)"
                      : code == QAudio::FatalError ? "the sound device failed" : QString("sound device error %1").arg((int)code);
            delete m_out; m_out = nullptr; result(false, e); return;
        }
        result(true, QString("%1, %2 Hz, buffer %3 ms (asked %4)").arg(info.deviceName()).arg(f.sampleRate())
                         .arg(m_out->bufferSize() * 1000 / (f.sampleRate() * 4)).arg(bufferMs));
    }
    void stopHere()
    {
        if (m_out) { m_out->stop(); delete m_out; m_out = nullptr; }
    }

    FluidSynthDevice *m_dev;
    QAudioOutput *m_out = nullptr;
    QThread m_thread;
};
