// midiio.h - small cross-platform MIDI input/output for PHP-musica
//   Windows: WinMM   (link winmm)
//   macOS:   CoreMIDI (link -framework CoreMIDI -framework CoreFoundation)
//   Linux:   ALSA sequencer (link -lasound)
// Only channel messages (note on/off, controllers, program change, pitch bend, pressure) are passed on;
// SysEx, clock and active sensing are dropped.
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <mmsystem.h>
#  ifdef _MSC_VER
#    pragma comment(lib, "winmm.lib")
#  endif
#elif defined(__APPLE__)
#  include <CoreMIDI/CoreMIDI.h>
#  include <CoreFoundation/CoreFoundation.h>
#else
#  include <alsa/asoundlib.h>
#  include <poll.h>
#endif

namespace midiio {

// called from a MIDI driver thread with one complete channel message (2 or 3 bytes)
using Callback = std::function<void(const unsigned char *msg, int len)>;

inline int channelMessageLength(unsigned char status)
{
    if (status < 0x80 || status >= 0xF0) return 0;
    unsigned char hi = status & 0xF0;
    return (hi == 0xC0 || hi == 0xD0) ? 2 : 3;
}

// turns a raw MIDI byte stream (with running status, SysEx, real-time bytes) into channel messages
class ByteParser {
public:
    void feed(const unsigned char *p, size_t n, const Callback &cb)
    {
        for (size_t i = 0; i < n; i++) feed(p[i], cb);
    }
    void feed(unsigned char b, const Callback &cb)
    {
        if (b >= 0xF8) return;                       // real-time: clock, active sensing ... ignored
        if (b == 0xF0) { m_sysex = true; m_status = 0; return; }
        if (b == 0xF7) { m_sysex = false; return; }
        if (m_sysex) {
            if (b < 0x80) return;                    // SysEx data
            m_sysex = false;                         // a status byte ends a broken SysEx
        }
        if (b >= 0xF0) {                             // system common: skip it and its data bytes
            m_status = 0;
            m_skip = (b == 0xF2) ? 2 : (b == 0xF1 || b == 0xF3) ? 1 : 0;
            return;
        }
        if (b >= 0x80) { m_status = b; m_n = 0; m_skip = 0; return; }
        if (m_skip > 0) { m_skip--; return; }
        if (!m_status) return;                       // data without a status: ignore
        m_data[m_n++] = b;
        int need = channelMessageLength(m_status) - 1;
        if (m_n >= need) {
            unsigned char msg[3] = { m_status, m_data[0], need > 1 ? m_data[1] : (unsigned char)0 };
            m_n = 0;                                 // running status: keep m_status
            if (cb) cb(msg, need + 1);
        }
    }
private:
    unsigned char m_status = 0, m_data[2] = {0, 0};
    int m_n = 0, m_skip = 0;
    bool m_sysex = false;
};

// =====================================================================================================
#if defined(_WIN32)

inline std::vector<std::string> inputs()
{
    std::vector<std::string> v;
    UINT n = midiInGetNumDevs();
    for (UINT i = 0; i < n; i++) {
        MIDIINCAPSA caps;
        v.push_back(midiInGetDevCapsA(i, &caps, sizeof caps) == MMSYSERR_NOERROR ? caps.szPname : "MIDI in " + std::to_string(i));
    }
    return v;
}
inline std::vector<std::string> outputs()
{
    std::vector<std::string> v;
    UINT n = midiOutGetNumDevs();
    for (UINT i = 0; i < n; i++) {
        MIDIOUTCAPSA caps;
        v.push_back(midiOutGetDevCapsA(i, &caps, sizeof caps) == MMSYSERR_NOERROR ? caps.szPname : "MIDI out " + std::to_string(i));
    }
    return v;
}

class In {
public:
    ~In() { close(); }
    bool open(int index, Callback cb, std::string *err = nullptr)
    {
        close();
        m_cb = std::move(cb);
        if (midiInOpen(&m_h, (UINT)index, (DWORD_PTR)&In::proc, (DWORD_PTR)this, CALLBACK_FUNCTION) != MMSYSERR_NOERROR) {
            m_h = nullptr; if (err) *err = "midiInOpen failed"; return false;
        }
        if (midiInStart(m_h) != MMSYSERR_NOERROR) {
            midiInClose(m_h); m_h = nullptr; if (err) *err = "midiInStart failed"; return false;
        }
        return true;
    }
    void close()
    {
        if (m_h) { midiInStop(m_h); midiInReset(m_h); midiInClose(m_h); m_h = nullptr; }
    }
    bool isOpen() const { return m_h != nullptr; }
private:
    static void CALLBACK proc(HMIDIIN, UINT msg, DWORD_PTR inst, DWORD_PTR p1, DWORD_PTR)
    {
        if (msg != MIM_DATA) return;
        In *self = reinterpret_cast<In *>(inst);
        unsigned char b[3] = { (unsigned char)(p1 & 0xFF), (unsigned char)((p1 >> 8) & 0xFF), (unsigned char)((p1 >> 16) & 0xFF) };
        int len = channelMessageLength(b[0]);
        if (len && self->m_cb) self->m_cb(b, len);
    }
    HMIDIIN m_h = nullptr;
    Callback m_cb;
};

class Out {
public:
    ~Out() { close(); }
    bool open(int index, std::string *err = nullptr)
    {
        close();
        if (midiOutOpen(&m_h, (UINT)index, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
            m_h = nullptr; if (err) *err = "midiOutOpen failed"; return false;
        }
        return true;
    }
    void close() { if (m_h) { midiOutReset(m_h); midiOutClose(m_h); m_h = nullptr; } }
    bool isOpen() const { return m_h != nullptr; }
    void send(const unsigned char *m, int len)
    {
        if (!m_h || len < 1) return;
        DWORD w = (DWORD)m[0] | (len > 1 ? (DWORD)m[1] << 8 : 0) | (len > 2 ? (DWORD)m[2] << 16 : 0);
        midiOutShortMsg(m_h, w);
    }
private:
    HMIDIOUT m_h = nullptr;
};

// =====================================================================================================
#elif defined(__APPLE__)

inline MIDIClientRef coreMidiClient()
{
    static MIDIClientRef c = 0;
    if (!c) MIDIClientCreate(CFSTR("PHP-musica"), nullptr, nullptr, &c);
    return c;
}
inline std::string endpointName(MIDIEndpointRef e)
{
    CFStringRef s = nullptr;
    if (MIDIObjectGetStringProperty(e, kMIDIPropertyDisplayName, &s) != noErr || !s)
        MIDIObjectGetStringProperty(e, kMIDIPropertyName, &s);
    char buf[256] = {0};
    if (s) { CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8); CFRelease(s); }
    return buf[0] ? buf : "MIDI port";
}
inline std::vector<std::string> inputs()
{
    std::vector<std::string> v;
    ItemCount n = MIDIGetNumberOfSources();
    for (ItemCount i = 0; i < n; i++) v.push_back(endpointName(MIDIGetSource(i)));
    return v;
}
inline std::vector<std::string> outputs()
{
    std::vector<std::string> v;
    ItemCount n = MIDIGetNumberOfDestinations();
    for (ItemCount i = 0; i < n; i++) v.push_back(endpointName(MIDIGetDestination(i)));
    return v;
}

class In {
public:
    ~In() { close(); }
    bool open(int index, Callback cb, std::string *err = nullptr)
    {
        close();
        if (index < 0 || (ItemCount)index >= MIDIGetNumberOfSources()) { if (err) *err = "no such MIDI input"; return false; }
        m_cb = std::move(cb);
        if (MIDIInputPortCreate(coreMidiClient(), CFSTR("PHP-musica in"), &In::proc, this, &m_port) != noErr) {
            m_port = 0; if (err) *err = "MIDIInputPortCreate failed"; return false;
        }
        m_src = MIDIGetSource((ItemCount)index);
        if (MIDIPortConnectSource(m_port, m_src, nullptr) != noErr) {
            MIDIPortDispose(m_port); m_port = 0; if (err) *err = "MIDIPortConnectSource failed"; return false;
        }
        return true;
    }
    void close()
    {
        if (m_port) { MIDIPortDisconnectSource(m_port, m_src); MIDIPortDispose(m_port); m_port = 0; }
    }
    bool isOpen() const { return m_port != 0; }
private:
    static void proc(const MIDIPacketList *list, void *ref, void *)
    {
        In *self = static_cast<In *>(ref);
        const MIDIPacket *p = &list->packet[0];
        for (UInt32 i = 0; i < list->numPackets; i++) {
            self->m_parser.feed(p->data, p->length, self->m_cb);
            p = MIDIPacketNext(p);
        }
    }
    MIDIPortRef m_port = 0;
    MIDIEndpointRef m_src = 0;
    ByteParser m_parser;
    Callback m_cb;
};

class Out {
public:
    ~Out() { close(); }
    bool open(int index, std::string *err = nullptr)
    {
        close();
        if (index < 0 || (ItemCount)index >= MIDIGetNumberOfDestinations()) { if (err) *err = "no such MIDI output"; return false; }
        if (MIDIOutputPortCreate(coreMidiClient(), CFSTR("PHP-musica out"), &m_port) != noErr) {
            m_port = 0; if (err) *err = "MIDIOutputPortCreate failed"; return false;
        }
        m_dst = MIDIGetDestination((ItemCount)index);
        return true;
    }
    void close() { if (m_port) { MIDIPortDispose(m_port); m_port = 0; } }
    bool isOpen() const { return m_port != 0; }
    void send(const unsigned char *m, int len)
    {
        if (!m_port || len < 1) return;
        Byte buf[128];
        MIDIPacketList *pl = reinterpret_cast<MIDIPacketList *>(buf);
        MIDIPacket *pk = MIDIPacketListInit(pl);
        pk = MIDIPacketListAdd(pl, sizeof buf, pk, 0, (ByteCount)len, m);
        if (pk) MIDISend(m_port, m_dst, pl);
    }
private:
    MIDIPortRef m_port = 0;
    MIDIEndpointRef m_dst = 0;
};

// =====================================================================================================
#else   // Linux: ALSA sequencer

struct SeqAddr { int client, port; std::string name; };

inline std::vector<SeqAddr> alsaPorts(bool wantInputs)
{
    std::vector<SeqAddr> v;
    snd_seq_t *h = nullptr;
    if (snd_seq_open(&h, "default", SND_SEQ_OPEN_DUPLEX, 0) < 0) return v;
    snd_seq_client_info_t *ci; snd_seq_port_info_t *pi;
    snd_seq_client_info_alloca(&ci); snd_seq_port_info_alloca(&pi);
    int self = snd_seq_client_id(h);
    unsigned int need = wantInputs ? (SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ)
                                   : (SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE);
    snd_seq_client_info_set_client(ci, -1);
    while (snd_seq_query_next_client(h, ci) >= 0) {
        int c = snd_seq_client_info_get_client(ci);
        if (c == self || c == SND_SEQ_CLIENT_SYSTEM) continue;
        snd_seq_port_info_set_client(pi, c);
        snd_seq_port_info_set_port(pi, -1);
        while (snd_seq_query_next_port(h, pi) >= 0) {
            unsigned int cap = snd_seq_port_info_get_capability(pi);
            if ((cap & need) != need || (cap & SND_SEQ_PORT_CAP_NO_EXPORT)) continue;
            v.push_back({c, snd_seq_port_info_get_port(pi),
                         std::string(snd_seq_client_info_get_name(ci)) + ": " + snd_seq_port_info_get_name(pi)});
        }
    }
    snd_seq_close(h);
    return v;
}
inline std::vector<std::string> inputs()  { std::vector<std::string> n; for (auto &a : alsaPorts(true))  n.push_back(a.name); return n; }
inline std::vector<std::string> outputs() { std::vector<std::string> n; for (auto &a : alsaPorts(false)) n.push_back(a.name); return n; }

class In {
public:
    ~In() { close(); }
    bool open(int index, Callback cb, std::string *err = nullptr)
    {
        close();
        std::vector<SeqAddr> ports = alsaPorts(true);
        if (index < 0 || index >= (int)ports.size()) { if (err) *err = "no such MIDI input"; return false; }
        if (snd_seq_open(&m_h, "default", SND_SEQ_OPEN_INPUT, 0) < 0) { m_h = nullptr; if (err) *err = "cannot open ALSA sequencer"; return false; }
        snd_seq_set_client_name(m_h, "PHP-musica");
        m_port = snd_seq_create_simple_port(m_h, "in", SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
                                            SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
        if (m_port < 0 || snd_seq_connect_from(m_h, m_port, ports[index].client, ports[index].port) < 0) {
            snd_seq_close(m_h); m_h = nullptr; if (err) *err = "cannot connect to " + ports[index].name; return false;
        }
        snd_seq_nonblock(m_h, 1);
        snd_midi_event_new(256, &m_dec);
        snd_midi_event_no_status(m_dec, 1);        // always full status bytes
        m_cb = std::move(cb);
        m_run = true;
        m_thread = std::thread([this] { loop(); });
        return true;
    }
    void close()
    {
        m_run = false;
        if (m_thread.joinable()) m_thread.join();
        if (m_dec) { snd_midi_event_free(m_dec); m_dec = nullptr; }
        if (m_h) { snd_seq_close(m_h); m_h = nullptr; }
    }
    bool isOpen() const { return m_h != nullptr; }
private:
    void loop()
    {
        int nfd = snd_seq_poll_descriptors_count(m_h, POLLIN);
        std::vector<struct pollfd> fds(nfd > 0 ? nfd : 1);
        snd_seq_poll_descriptors(m_h, fds.data(), (unsigned)fds.size(), POLLIN);
        unsigned char buf[256];
        while (m_run) {
            if (poll(fds.data(), (nfds_t)fds.size(), 100) <= 0) continue;   // wake up every 100 ms to see m_run
            snd_seq_event_t *ev = nullptr;
            while (snd_seq_event_input(m_h, &ev) >= 0 && ev) {
                long n = snd_midi_event_decode(m_dec, buf, sizeof buf, ev);
                if (n > 0) m_parser.feed(buf, (size_t)n, m_cb);
                ev = nullptr;
            }
        }
    }
    snd_seq_t *m_h = nullptr;
    snd_midi_event_t *m_dec = nullptr;
    int m_port = -1;
    std::atomic<bool> m_run{false};
    std::thread m_thread;
    ByteParser m_parser;
    Callback m_cb;
};

class Out {
public:
    ~Out() { close(); }
    bool open(int index, std::string *err = nullptr)
    {
        close();
        std::vector<SeqAddr> ports = alsaPorts(false);
        if (index < 0 || index >= (int)ports.size()) { if (err) *err = "no such MIDI output"; return false; }
        if (snd_seq_open(&m_h, "default", SND_SEQ_OPEN_OUTPUT, 0) < 0) { m_h = nullptr; if (err) *err = "cannot open ALSA sequencer"; return false; }
        snd_seq_set_client_name(m_h, "PHP-musica");
        m_port = snd_seq_create_simple_port(m_h, "out", SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ,
                                            SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
        if (m_port < 0 || snd_seq_connect_to(m_h, m_port, ports[index].client, ports[index].port) < 0) {
            snd_seq_close(m_h); m_h = nullptr; if (err) *err = "cannot connect to " + ports[index].name; return false;
        }
        snd_midi_event_new(256, &m_enc);
        return true;
    }
    void close()
    {
        std::lock_guard<std::mutex> l(m_mu);
        if (m_enc) { snd_midi_event_free(m_enc); m_enc = nullptr; }
        if (m_h) { snd_seq_close(m_h); m_h = nullptr; }
    }
    bool isOpen() const { return m_h != nullptr; }
    void send(const unsigned char *m, int len)
    {
        std::lock_guard<std::mutex> l(m_mu);
        if (!m_h || len < 1) return;
        snd_seq_event_t ev;
        snd_seq_ev_clear(&ev);
        snd_midi_event_reset_encode(m_enc);
        if (snd_midi_event_encode(m_enc, m, len, &ev) <= 0 || ev.type == SND_SEQ_EVENT_NONE) return;
        snd_seq_ev_set_source(&ev, m_port);
        snd_seq_ev_set_subs(&ev);
        snd_seq_ev_set_direct(&ev);
        snd_seq_event_output_direct(m_h, &ev);
    }
private:
    std::mutex m_mu;
    snd_seq_t *m_h = nullptr;
    snd_midi_event_t *m_enc = nullptr;
    int m_port = -1;
};

#endif

} // namespace midiio
