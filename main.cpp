/*
    PHP-musica client (Qt 5.12+) - play MIDI together through the PHP relay (index.php).

    - Log in, create or join a room with its code, pick a device name and instrument.
    - MIDI keyboard in / MIDI out on Windows (WinMM), macOS (CoreMIDI) and Linux (ALSA): see midiio.h.
    - Every note is sent with the time it was played (clock synced with the server). Incoming notes are played
      at that time + your buffer by a timing thread, so the rhythm survives network jitter.
    - Each other player gets their own MIDI channel + instrument on your output (drums stay on channel 10).
    - Players table: measured delay from each player to you, and how many notes arrived too late for the buffer.
    - WAV sharing within the room.
    - Built-in FluidLite SoundFont synth (synth.h): hear everyone through the speakers without any MIDI gear.

    Build:  qmake && make        (see musica.pro)
    Test/automation mode (no window needed, e.g. QT_QPA_PLATFORM=offscreen):
      ./musica --server URL --user NAME --password PW (--join CODE | --create NAME) --device NAME
               [--program N] [--buffer MS] [--play N] [--seconds S] [--report FILE]
*/

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCommandLineParser>
#include <QDateTime>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHttpMultiPart>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMediaPlayer>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
// HTTP/2 stays OFF: Qt's HTTP/2 made every send slower on timepay.ca (first key 140-230 ms vs 92 ms over HTTP/1.1).
// Qt 6 turns it on by default, so it is switched off explicitly (the attribute was renamed in Qt 5.15).
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
#define MUSICA_HTTP2_ATTR QNetworkRequest::Http2AllowedAttribute
#else
#define MUSICA_HTTP2_ATTR QNetworkRequest::HTTP2AllowedAttribute
#endif
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QRandomGenerator>
#include <QSettings>
#include <QSpinBox>
#include <QTableWidget>
#include <QTimer>
#include <QUrlQuery>
#include <QVBoxLayout>
#include <QSlider>
#include <QDir>
#include <QCoreApplication>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <queue>
#include <thread>
#include <memory>

#include "midiio.h"
#include "synth.h"

// ------------------------------------------------------------------------------------------- clock
// one monotonic clock for everything; server time = steadyMs() + offset
static double steadyMs()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ------------------------------------------------------------------------------------------- timing thread
// plays MIDI messages at an exact moment (steadyMs clock); the sink runs on this thread
struct TimedMsg {
    double due;
    unsigned char b[3];
    int len;
    qint64 seq;
    bool operator>(const TimedMsg &o) const { return due != o.due ? due > o.due : seq > o.seq; }
};

class Scheduler {
public:
    using Sink = std::function<void(const TimedMsg &, double lateMs)>;
    ~Scheduler() { stop(); }
    void start(Sink sink)
    {
        stop();
        m_sink = std::move(sink);
        m_run = true;
        m_thread = std::thread([this] { loop(); });
    }
    void stop()
    {
        { std::lock_guard<std::mutex> l(m_mu); m_run = false; }
        m_cv.notify_all();
        if (m_thread.joinable()) m_thread.join();
    }
    void at(double due, const unsigned char *b, int len)
    {
        TimedMsg m; m.due = due; m.len = len; m.b[0] = b[0]; m.b[1] = len > 1 ? b[1] : 0; m.b[2] = len > 2 ? b[2] : 0;
        { std::lock_guard<std::mutex> l(m_mu); m.seq = m_seq++; m_q.push(m); }
        m_cv.notify_all();
    }
    void clear() { std::lock_guard<std::mutex> l(m_mu); m_q = decltype(m_q)(); }
private:
    void loop()
    {
        std::unique_lock<std::mutex> l(m_mu);
        while (m_run) {
            if (m_q.empty()) { m_cv.wait(l); continue; }
            double due = m_q.top().due, now = steadyMs();
            if (due > now + 0.2) {
                auto tp = std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                              std::chrono::duration<double, std::milli>(due)));
                m_cv.wait_until(l, tp);
                continue;
            }
            TimedMsg m = m_q.top(); m_q.pop();
            l.unlock();
            if (m_sink) m_sink(m, steadyMs() - m.due);
            l.lock();
        }
    }
    std::priority_queue<TimedMsg, std::vector<TimedMsg>, std::greater<TimedMsg>> m_q;
    std::mutex m_mu;
    std::condition_variable m_cv;
    std::thread m_thread;
    bool m_run = false;
    qint64 m_seq = 0;
    Sink m_sink;
};

// ------------------------------------------------------------------------------------------- events
static const QEvent::Type MidiInputEventType = static_cast<QEvent::Type>(QEvent::User + 1);
class MidiInputEvent : public QEvent {
public:
    MidiInputEvent(const unsigned char *b, int n, double t) : QEvent(MidiInputEventType), len(n), when(t)
    { m[0] = b[0]; m[1] = n > 1 ? b[1] : 0; m[2] = n > 2 ? b[2] : 0; }
    unsigned char m[3]; int len; double when;
};

struct PlayerStats {
    QString username, device;
    int program = 0, channel = -1;
    std::deque<double> delays;                       // last 60 measured delays (ms)
    int late = 0, notes = 0, dropped = 0;
    bool droppedOn[16][128] = {};                    // note-on skipped for lateness: skip its note-off too
    bool sounding[16][128] = {};                     // note-on played and its note-off not yet
    double pendingOff[16][128] = {};                 // a note-off that overtook its note-on (parallel sends): its t
    double lastNote = 0;                             // steadyMs of the last note (auto buffer: active players only)
};

static const QList<QPair<int, QString>> &instruments()
{
    static const QList<QPair<int, QString>> l = {
        {0, "Piano"}, {4, "Electric piano"}, {11, "Vibraphone"}, {16, "Organ"}, {24, "Nylon guitar"}, {29, "Overdrive guitar"},
        {33, "Bass"}, {40, "Violin"}, {48, "Strings"}, {56, "Trumpet"}, {65, "Sax"}, {73, "Flute"}, {80, "Square lead"},
        {81, "Saw lead"}, {89, "Warm pad"}, {118, "Synth drum"}};
    return l;
}
static QString instrumentName(int p)
{
    for (const auto &i : instruments()) if (i.first == p) return i.second;
    return QString("program %1").arg(p);
}

struct TestOptions {
    bool enabled = false;
    QString server, user, password, join, create, device, report, screenshot, soundfont;
    int program = 0, buffer = 40, play = 0, seconds = 10, drop = -1, tolerance = -1, autobuffer = -1, playthrough = -1, usesf = -1, testsound = 0, playgap = 150, chordgap = 0, parallel = -1;
};

// ------------------------------------------------------------------------------------------- window
class MainWindow : public QWidget {
public:
    explicit MainWindow(const TestOptions &t, QWidget *parent = nullptr);
    ~MainWindow() override;

protected:
    bool event(QEvent *e) override;

private:
    // network
    QNetworkReply *api(const QString &action, const QJsonObject *body = nullptr,
                       const QList<QPair<QString, QString>> &query = {});
    void onJson(QNetworkReply *r, std::function<void(const QJsonDocument &)> ok,
                std::function<void(const QString &)> fail = nullptr);
    QUrl urlFor(const QString &action, const QList<QPair<QString, QString>> &query = {}) const;

    void doLogin();
    void doLogout();
    void loadRooms();
    void createRoom();
    void joinRoom();
    void enterRoom(const QJsonObject &room);
    void connectDevice();
    void syncClock(int samplesLeft = 8);
    void startPolling();
    void stopPolling();
    void poll(int gen);
    void handleEvents(const QJsonArray &events, double arrival);
    void refreshPlayers();

    // MIDI
    void sendMidi(const unsigned char *m, int len, double whenSteady);
    void flushOutbox();
    void refreshMidiPorts();
    void openInput();
    void openOutput();
    int channelFor(int deviceId, PlayerStats &p);
    void output(const TimedMsg &m, double late);
    void allNotesOff();
    void startSynth();
    void loadSoundFont(const QString &path);
    QString findSoundFont() const;

    void uploadWav();
    void playSelectedWav();
    void log(const QString &s);
    void report(const QJsonObject &o);
    void runTestStep();

    double serverNow() const { return steadyMs() + m_offset; }

    // widgets
    QLineEdit *m_server, *m_user, *m_pass, *m_newRoom, *m_joinCode, *m_device, *m_wavFile;
    QPushButton *m_loginBtn, *m_logoutBtn, *m_createBtn, *m_joinBtn, *m_enterBtn, *m_copyBtn, *m_connectBtn;
    QComboBox *m_rooms, *m_program, *m_in, *m_out;
    QLabel *m_roomLabel, *m_status, *m_clockLabel;
    QSpinBox *m_buffer, *m_channelSpin, *m_noteSpin, *m_velSpin;
    QCheckBox *m_hearMe, *m_ownChannels, *m_synthOn, *m_dropLate, *m_autoBuf, *m_parallel;
    QComboBox *m_playThrough;                            // built-in synth / MIDI output / both
    std::atomic<bool> m_routeMidi{true};
    QSpinBox *m_lateTol;
    void autoBuffer();
    QLineEdit *m_sfPath;
    QCheckBox *m_useSf;                                  // unticked: the simple built-in tones instead of the SoundFont
    void applySoundSource();
    QSlider *m_volume;
    QSpinBox *m_audioBuf;
    QLabel *m_synthStatus;
    QString m_audioInfo;
    QTableWidget *m_players;
    QListWidget *m_events, *m_wavList;
    QPlainTextEdit *m_logBox;

    QNetworkAccessManager *m_net;
    QMediaPlayer *m_player;
    std::unique_ptr<QSettings> m_settingsOwner;          // test mode: a throwaway file, never your real settings
    QSettings &m_settings;

    QString m_token, m_username;
    QJsonObject m_room;
    int m_deviceId = 0;
    qint64 m_lastId = 0;
    int m_pollGen = 0;
    QPointer<QNetworkReply> m_pollReply;
    double m_offset = 0, m_rtt = 0, m_bestRtt = 1e9, m_bestOffset = 0;
    bool m_clockSynced = false;
    std::deque<double> m_sendDelays;
    bool m_urlSend = true;                               // notes in the URL (needs the new index.php); falls back to a body                     // played here -> reached the server (ms), last 20 batches
    void updateClockLabel();                          // until the first sync, note times cannot be trusted

    QJsonArray m_outbox;
    int m_inflight = 0;                                  // sends on their way
    double m_warmUntil = 0;                              // until then 3 connections to the server are open and idle
    std::deque<double> m_reqTimes;                       // when this app started its requests (last second)
    int recentRequests() {
        const double now = steadyMs();
        while (!m_reqTimes.empty() && now - m_reqTimes.front() > 1000) m_reqTimes.pop_front();
        return (int)m_reqTimes.size();
    }
    QTimer *m_warmTimer = nullptr;
    void warmConnections();

    midiio::In m_midiIn;
    midiio::Out m_midiOut;
    std::mutex m_outMu;
    Scheduler m_sched;
    FluidSynthDevice *m_synth = nullptr;
    SynthOutput *m_audio = nullptr;
    std::atomic<bool> m_useSynth{false};
    std::atomic<int> m_synthMsgs{0}, m_midiOutMsgs{0};
    std::map<int, PlayerStats> m_stats;
    unsigned m_usedChannels = 0;

    TestOptions m_test;
    int m_testStep = 0;
    QFile m_reportFile;
    std::mutex m_reportMu;
};

MainWindow::MainWindow(const TestOptions &t, QWidget *parent)
    : QWidget(parent),
      m_settingsOwner(t.enabled ? new QSettings(QDir::tempPath() + QString("/musica-test-%1.ini").arg(QCoreApplication::applicationPid()), QSettings::IniFormat)
                                : new QSettings("PHP-musica", "client")),
      m_settings(*m_settingsOwner), m_test(t)
{
    setWindowTitle("PHP-musica");
    m_net = new QNetworkAccessManager(this);
    m_player = new QMediaPlayer(this);

    m_server = new QLineEdit(m_settings.value("server", "http://127.0.0.1/musica/index.php").toString());
    m_user = new QLineEdit(m_settings.value("user").toString());
    m_pass = new QLineEdit; m_pass->setEchoMode(QLineEdit::Password);
    m_loginBtn = new QPushButton("Log in / create account");
    m_logoutBtn = new QPushButton("Log out");

    m_rooms = new QComboBox; m_rooms->setMinimumWidth(220);
    m_enterBtn = new QPushButton("Enter room");
    m_newRoom = new QLineEdit; m_newRoom->setPlaceholderText("new room name");
    m_createBtn = new QPushButton("Create room");
    m_joinCode = new QLineEdit; m_joinCode->setPlaceholderText("join code"); m_joinCode->setMaximumWidth(120);
    m_joinBtn = new QPushButton("Join");
    m_roomLabel = new QLabel("no room");
    m_copyBtn = new QPushButton("Copy code");

    m_device = new QLineEdit(m_settings.value("device", QString("qt-%1").arg(QRandomGenerator::global()->bounded(1000, 9999))).toString());
    m_program = new QComboBox;
    for (const auto &i : instruments()) m_program->addItem(i.second, i.first);
    m_connectBtn = new QPushButton("Play in this room");
    m_status = new QLabel("not playing");

    m_in = new QComboBox; m_out = new QComboBox;
    m_in->setMinimumWidth(200); m_out->setMinimumWidth(200);
    QPushButton *refreshBtn = new QPushButton("Refresh MIDI");
    m_hearMe = new QCheckBox("hear myself (my playing to my output / synth)");
    m_ownChannels = new QCheckBox("own channel + instrument per player"); m_ownChannels->setChecked(true);
    m_synthOn = new QCheckBox("built-in synth (FluidLite)"); m_synthOn->setChecked(m_settings.value("synth", true).toBool());
    m_synthOn->hide();                                   // driven by "play through" below
    // one choice instead of two switches: with a MIDI output picked AND the synth on, every note sounded twice
    m_playThrough = new QComboBox;
    m_playThrough->addItem("built-in synth (speakers)", 0);
    m_playThrough->addItem("MIDI output only", 1);
    m_playThrough->addItem("both", 2);
    m_playThrough->setToolTip("where the notes are played: the app's own synth, the MIDI output picked in \"out\", or both");
    m_playThrough->setCurrentIndex(m_settings.value("playthrough", m_settings.value("synth", true).toBool() ? 0 : 1).toInt());
    m_sfPath = new QLineEdit(m_settings.value("soundfont").toString()); m_sfPath->setPlaceholderText("SoundFont .sf2 / .sf3");
    QPushButton *sfBrowse = new QPushButton("...");
    m_volume = new QSlider(Qt::Horizontal); m_volume->setRange(0, 100); m_volume->setValue(m_settings.value("volume", 60).toInt()); m_volume->setMinimumWidth(140); m_volume->setMaximumWidth(220);
    m_audioBuf = new QSpinBox; m_audioBuf->setRange(5, 200); m_audioBuf->setSuffix(" ms"); m_audioBuf->setValue(m_settings.value("audiobuffer", 20).toInt());
    m_synthStatus = new QLabel("synth off");
    m_buffer = new QSpinBox; m_buffer->setRange(0, 1000); m_buffer->setSuffix(" ms"); m_buffer->setValue(m_settings.value("buffer", 40).toInt());
    m_dropLate = new QCheckBox("drop notes later than"); m_dropLate->setChecked(m_settings.value("droplate", true).toBool());
    m_dropLate->setToolTip("A note that arrives after its play time (+ this tolerance) is skipped instead of played late,\n"
                           "so a network hiccup does not come out as a burst of fast notes. Its note-off is skipped too.");
    m_lateTol = new QSpinBox; m_lateTol->setRange(0, 500); m_lateTol->setSuffix(" ms"); m_lateTol->setValue(m_settings.value("latetol", 30).toInt());
    m_autoBuf = new QCheckBox("auto buffer"); m_autoBuf->setChecked(m_settings.value("autobuffer", false).toBool());
    m_autoBuf->setToolTip("Sets the buffer just above the real delay of the other players (90% of their notes in time),\n"
                          "e.g. ~400 ms on Starlink: everything plays in rhythm, just later.");

    m_channelSpin = new QSpinBox; m_channelSpin->setRange(1, 16);
    m_noteSpin = new QSpinBox; m_noteSpin->setRange(0, 127); m_noteSpin->setValue(60);
    m_velSpin = new QSpinBox; m_velSpin->setRange(1, 127); m_velSpin->setValue(100);
    QPushButton *noteOn = new QPushButton("Note on"), *noteOff = new QPushButton("Note off");

    m_wavFile = new QLineEdit;
    QPushButton *browse = new QPushButton("..."), *upload = new QPushButton("Share WAV"), *play = new QPushButton("Play selected WAV");

    m_clockLabel = new QLabel;
    m_players = new QTableWidget(0, 5);
    m_players->setHorizontalHeaderLabels({"player", "device", "instrument", "delay to you", "late / dropped"});
    m_players->horizontalHeader()->setStretchLastSection(true);
    m_players->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_players->setMaximumHeight(150);
    m_events = new QListWidget; m_wavList = new QListWidget; m_wavList->setMaximumHeight(90);
    m_logBox = new QPlainTextEdit; m_logBox->setReadOnly(true); m_logBox->setMaximumBlockCount(1000);

    // layout
    QVBoxLayout *v = new QVBoxLayout(this);
    QFormLayout *f = new QFormLayout;
    f->addRow("Server URL", m_server);
    QHBoxLayout *lr = new QHBoxLayout; lr->addWidget(m_user); lr->addWidget(new QLabel("password")); lr->addWidget(m_pass);
    lr->addWidget(m_loginBtn); lr->addWidget(m_logoutBtn);
    f->addRow("Name", lr);
    QHBoxLayout *rr = new QHBoxLayout; rr->addWidget(m_rooms); rr->addWidget(m_enterBtn); rr->addWidget(m_newRoom);
    rr->addWidget(m_createBtn); rr->addWidget(m_joinCode); rr->addWidget(m_joinBtn);
    f->addRow("Room", rr);
    QHBoxLayout *cr = new QHBoxLayout; cr->addWidget(m_roomLabel, 1); cr->addWidget(m_copyBtn);
    f->addRow("Current", cr);
    QHBoxLayout *dr = new QHBoxLayout; dr->addWidget(m_device); dr->addWidget(new QLabel("instrument")); dr->addWidget(m_program);
    dr->addWidget(m_connectBtn); dr->addWidget(m_status, 1);
    f->addRow("Device", dr);
    QHBoxLayout *mr = new QHBoxLayout; mr->addWidget(new QLabel("in")); mr->addWidget(m_in); mr->addWidget(new QLabel("out"));
    mr->addWidget(m_out); mr->addWidget(refreshBtn); mr->addStretch(1);
    f->addRow("MIDI", mr);
    QHBoxLayout *br = new QHBoxLayout; br->addWidget(new QLabel("buffer")); br->addWidget(m_buffer); br->addWidget(m_autoBuf);
    m_parallel = new QCheckBox("parallel sends"); m_parallel->setChecked(m_settings.value("parallel", false).toBool());
    m_parallel->setToolTip("Sends a quick 2nd/3rd key at once instead of after the first send comes back.\n"
                           "Only for a server WITHOUT a requests-per-second limit: timepay.ca slows down an address\n"
                           "making more than ~7 requests a second, and there one request at a time (off) works best.");
    br->addWidget(m_dropLate); br->addWidget(m_lateTol); br->addWidget(m_parallel); br->addStretch(1);
    f->addRow("Playback", br);
    QHBoxLayout *br2 = new QHBoxLayout; br2->addWidget(m_ownChannels); br2->addWidget(m_hearMe); br2->addStretch(1);
    f->addRow("", br2);
    QHBoxLayout *sr = new QHBoxLayout; sr->addWidget(new QLabel("play through")); sr->addWidget(m_playThrough);
    m_useSf = new QCheckBox("SoundFont"); m_useSf->setChecked(m_settings.value("usesoundfont", true).toBool());
    m_useSf->setToolTip("ticked: instruments from the SoundFont file; unticked: the simple built-in tones");
    sr->addWidget(m_useSf); sr->addWidget(m_sfPath, 1); sr->addWidget(sfBrowse);
    f->addRow("Synth", sr);
    QHBoxLayout *sr2 = new QHBoxLayout;                  // own row: the slider and path field need the width
    sr2->addWidget(new QLabel("volume")); sr2->addWidget(m_volume); sr2->addWidget(new QLabel("audio buffer")); sr2->addWidget(m_audioBuf);
    // plays straight through this app's synth - no network, no other players: if this beep comes late too,
    // the delay is the sound output (audio buffer), not the connection
    QPushButton *testSound = new QPushButton("test sound");
    testSound->setObjectName("testSound");
    testSound->setToolTip("plays an A (440 Hz) for half a second through the built-in synth, nothing else involved");
    sr2->addWidget(testSound);
    sr2->addStretch(1);
    f->addRow("", sr2);
    f->addRow("", m_synthStatus);
    QHBoxLayout *tr = new QHBoxLayout; tr->addWidget(new QLabel("channel")); tr->addWidget(m_channelSpin); tr->addWidget(new QLabel("note"));
    tr->addWidget(m_noteSpin); tr->addWidget(new QLabel("velocity")); tr->addWidget(m_velSpin); tr->addWidget(noteOn); tr->addWidget(noteOff);
    tr->addStretch(1);
    f->addRow("Test note", tr);
    QHBoxLayout *wr = new QHBoxLayout; wr->addWidget(m_wavFile); wr->addWidget(browse); wr->addWidget(upload); wr->addWidget(play);
    f->addRow("WAV", wr);
    v->addLayout(f);
    QHBoxLayout *ph = new QHBoxLayout; ph->addWidget(new QLabel("<b>Players</b>")); ph->addWidget(m_clockLabel); ph->addStretch(1);
    v->addLayout(ph);
    v->addWidget(m_players);
    v->addWidget(new QLabel("Shared WAVs")); v->addWidget(m_wavList);
    v->addWidget(new QLabel("Events")); v->addWidget(m_events, 1);
    v->addWidget(new QLabel("Log")); v->addWidget(m_logBox, 1);
    resize(1000, 860);

    connect(m_loginBtn, &QPushButton::clicked, this, [this] { doLogin(); });
    connect(m_pass, &QLineEdit::returnPressed, this, [this] { doLogin(); });
    connect(m_logoutBtn, &QPushButton::clicked, this, [this] { doLogout(); });
    connect(m_createBtn, &QPushButton::clicked, this, [this] { createRoom(); });
    connect(m_joinBtn, &QPushButton::clicked, this, [this] { joinRoom(); });
    connect(m_enterBtn, &QPushButton::clicked, this, [this] {
        if (m_rooms->currentIndex() >= 0) enterRoom(QJsonDocument::fromJson(m_rooms->currentData().toByteArray()).object()); });
    connect(m_copyBtn, &QPushButton::clicked, this, [this] { QApplication::clipboard()->setText(m_room["code"].toString()); });
    connect(m_connectBtn, &QPushButton::clicked, this, [this] { connectDevice(); });
    connect(refreshBtn, &QPushButton::clicked, this, [this] { refreshMidiPorts(); });
    connect(m_in, QOverload<int>::of(&QComboBox::activated), this, [this](int) { openInput(); });
    connect(m_out, QOverload<int>::of(&QComboBox::activated), this, [this](int) { openOutput(); });
    connect(m_program, QOverload<int>::of(&QComboBox::activated), this, [this](int) {
        if (!m_deviceId) return;
        unsigned char pc[2] = { (unsigned char)(0xC0 | (m_channelSpin->value() - 1)), (unsigned char)m_program->currentData().toInt() };
        sendMidi(pc, 2, steadyMs());
        connectDevice();                       // tells the server (players list) about the new instrument
    });
    connect(m_buffer, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int v) { m_settings.setValue("buffer", v); });
    connect(m_dropLate, &QCheckBox::toggled, this, [this](bool on) { m_settings.setValue("droplate", on); });
    connect(m_parallel, &QCheckBox::toggled, this, [this](bool on) { m_settings.setValue("parallel", on); if (on) warmConnections(); });
    connect(m_lateTol, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int v) { m_settings.setValue("latetol", v); });
    connect(m_autoBuf, &QCheckBox::toggled, this, [this](bool on) { m_settings.setValue("autobuffer", on); m_buffer->setEnabled(!on); });
    m_buffer->setEnabled(!m_autoBuf->isChecked());
    QTimer *ab = new QTimer(this);
    connect(ab, &QTimer::timeout, this, [this] { autoBuffer(); });
    ab->start(1000);
    connect(m_synthOn, &QCheckBox::toggled, this, [this](bool on) { m_settings.setValue("synth", on); startSynth(); });
    connect(m_playThrough, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int i) {
        m_settings.setValue("playthrough", i);
        m_routeMidi = (i != 0);
        allNotesOff();                                   // nothing left hanging on the side that was switched off
        m_synthOn->setChecked(i != 1);
    });
    m_routeMidi = (m_playThrough->currentIndex() != 0);
    m_synthOn->setChecked(m_playThrough->currentIndex() != 1);
    connect(sfBrowse, &QPushButton::clicked, this, [this] {
        QString p = QFileDialog::getOpenFileName(this, "Choose a SoundFont", QFileInfo(m_sfPath->text()).absolutePath(), "SoundFonts (*.sf2 *.sf3)");
        if (!p.isEmpty()) { m_sfPath->setText(p); if (!m_useSf->isChecked()) m_useSf->setChecked(true); else applySoundSource(); } });
    connect(m_sfPath, &QLineEdit::editingFinished, this, [this] { applySoundSource(); });
    connect(testSound, &QPushButton::clicked, this, [this] {
        if (!m_useSynth) { log("Test sound: the built-in synth is not playing (" + m_synthStatus->text() + ")"); return; }
        unsigned char on[3] = {0x9F, 69, 110}, off[3] = {0x8F, 69, 0};   // channel 16, which players never get
        m_synth->midi(on, 3); m_synthMsgs++;
        QTimer::singleShot(500, this, [this, off] { m_synth->midi(off, 3); });
        log(QString("Test sound: A 440 Hz (%1). If it starts late, the delay is the sound output - try a smaller audio buffer.")
                .arg(m_synth->usingSimpleTones() ? "simple tone" : "SoundFont"));
    });
    connect(m_useSf, &QCheckBox::toggled, this, [this](bool on) { m_settings.setValue("usesoundfont", on); m_sfPath->setEnabled(on); applySoundSource(); });
    m_sfPath->setEnabled(m_useSf->isChecked());
    connect(m_volume, &QSlider::valueChanged, this, [this](int v) { m_settings.setValue("volume", v); m_synth->setGain(v / 100.0f); });
    connect(m_audioBuf, &QSpinBox::editingFinished, this, [this] { m_settings.setValue("audiobuffer", m_audioBuf->value()); startSynth(); });
    connect(noteOn, &QPushButton::clicked, this, [this] {
        unsigned char m[3] = { (unsigned char)(0x90 | (m_channelSpin->value() - 1)), (unsigned char)m_noteSpin->value(), (unsigned char)m_velSpin->value() };
        sendMidi(m, 3, steadyMs()); });
    connect(noteOff, &QPushButton::clicked, this, [this] {
        unsigned char m[3] = { (unsigned char)(0x80 | (m_channelSpin->value() - 1)), (unsigned char)m_noteSpin->value(), 0 };
        sendMidi(m, 3, steadyMs()); });
    connect(browse, &QPushButton::clicked, this, [this] {
        QString p = QFileDialog::getOpenFileName(this, "Choose WAV", QString(), "WAV files (*.wav)");
        if (!p.isEmpty()) m_wavFile->setText(p); });
    connect(upload, &QPushButton::clicked, this, [this] { uploadWav(); });
    connect(play, &QPushButton::clicked, this, [this] { playSelectedWav(); });

    QTimer *players = new QTimer(this);
    connect(players, &QTimer::timeout, this, [this] { refreshPlayers(); });
    players->start(3000);
    QTimer *clock = new QTimer(this);
    connect(clock, &QTimer::timeout, this, [this] { if (!m_token.isEmpty()) syncClock(); });
    clock->start(15000);
    QTimer *ping = new QTimer(this);
    connect(ping, &QTimer::timeout, this, [this] {
        if (!m_deviceId) return;
        QJsonObject b{{"device_id", m_deviceId}};
        QNetworkReply *r = api("ping", &b); connect(r, &QNetworkReply::finished, r, &QObject::deleteLater); });
    ping->start(30000);

    m_synth = new FluidSynthDevice(44100);
    m_synth->setGain(m_volume->value() / 100.0f);
    m_audio = new SynthOutput(m_synth);
    m_sched.start([this](const TimedMsg &m, double late) { output(m, late); });
    refreshMidiPorts();

    m_token = m_settings.value("token").toString();
    m_username = m_settings.value("user").toString();
    if (m_test.enabled) {
        m_server->setText(m_test.server); m_user->setText(m_test.user); m_pass->setText(m_test.password);
        m_device->setText(m_test.device); m_buffer->setValue(m_test.buffer);
        if (m_test.drop >= 0) m_dropLate->setChecked(m_test.drop != 0);
        if (m_test.tolerance >= 0) m_lateTol->setValue(m_test.tolerance);
        if (m_test.autobuffer >= 0) m_autoBuf->setChecked(m_test.autobuffer != 0);
        if (m_test.parallel >= 0) m_parallel->setChecked(m_test.parallel != 0);
        if (m_test.playthrough >= 0) m_playThrough->setCurrentIndex(m_test.playthrough);
        if (m_test.usesf >= 0) m_useSf->setChecked(m_test.usesf != 0);
        if (m_test.testsound) QTimer::singleShot(4000, this, [this] {
            if (QPushButton *b = findChild<QPushButton *>("testSound")) b->click(); });
        m_program->setCurrentIndex(std::max(0, m_program->findData(m_test.program)));
        if (!m_test.soundfont.isEmpty()) { m_sfPath->setText(m_test.soundfont); m_playThrough->setCurrentIndex(0); }
        m_token.clear();
        if (!m_test.report.isEmpty()) { m_reportFile.setFileName(m_test.report); m_reportFile.open(QIODevice::WriteOnly | QIODevice::Truncate); }
        QTimer::singleShot(0, this, [this] { runTestStep(); });
        QTimer::singleShot(m_test.seconds * 1000, this, [this] {
            refreshPlayers();
            if (!m_test.screenshot.isEmpty()) grab().save(m_test.screenshot);
            report(QJsonObject{{"type", "done"}, {"offset", m_offset}, {"rtt", m_rtt}, {"synth_msgs", m_synthMsgs.load()}, {"midi_out_msgs", m_midiOutMsgs.load()}, {"simple_tones", m_synth->usingSimpleTones()}, {"buffer", m_buffer->value()},
                               {"synth_frames", (double)m_synth->framesRendered()}, {"synth_on", m_useSynth.load()}});
            qApp->quit(); });
    }
    if (m_sfPath->text().isEmpty()) m_sfPath->setText(findSoundFont());
    startSynth();
    if (m_test.enabled) {
        // the test steps were queued above
    } else if (!m_token.isEmpty()) {
        log("Welcome back, " + m_username + ".");
        loadRooms();
        syncClock();
    } else {
        log("Enter the server URL, a name and a password (a new name creates an account).");
    }
}

MainWindow::~MainWindow()
{
    stopPolling();
    m_midiIn.close();
    allNotesOff();
    m_sched.stop();
    m_useSynth = false;
    delete m_audio;                                  // stops the audio thread first
    delete m_synth;
    {
        std::lock_guard<std::mutex> l(m_outMu);
        m_midiOut.close();
    }
    if (m_test.enabled) {                              // remove the throwaway test settings file
        QString f = m_settings.fileName();
        m_settingsOwner.reset();                       // (m_settings is not used after this)
        QFile::remove(f);
    }
}

// ------------------------------------------------------------------------------------------- network
QUrl MainWindow::urlFor(const QString &action, const QList<QPair<QString, QString>> &query) const
{
    QUrl u(m_server->text().trimmed());
    QUrlQuery q;
    q.addQueryItem("action", action);
    for (const auto &p : query) q.addQueryItem(p.first, p.second);
    u.setQuery(q);
    return u;
}

QNetworkReply *MainWindow::api(const QString &action, const QJsonObject *body, const QList<QPair<QString, QString>> &query)
{
    QNetworkRequest req(urlFor(action, query));
    req.setAttribute(MUSICA_HTTP2_ATTR, false);
    m_reqTimes.push_back(steadyMs());
    if (!m_token.isEmpty()) req.setRawHeader("Authorization", "Bearer " + m_token.toUtf8());
    QNetworkReply *r;
    if (body) {
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        r = m_net->post(req, QJsonDocument(*body).toJson(QJsonDocument::Compact));
    } else r = m_net->get(req);
    return r;
}

void MainWindow::onJson(QNetworkReply *r, std::function<void(const QJsonDocument &)> ok, std::function<void(const QString &)> fail)
{
    connect(r, &QNetworkReply::finished, this, [this, r, ok, fail] {
        r->deleteLater();
        QJsonDocument d = QJsonDocument::fromJson(r->readAll());
        if (r->error() != QNetworkReply::NoError) {
            QString msg = d.isObject() && d.object().contains("error") ? d.object()["error"].toString() : r->errorString();
            if (r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 401 && !m_token.isEmpty() && msg == "invalid token") {
                log("Your login expired, please log in again.");
                m_token.clear(); m_settings.remove("token"); stopPolling();
            }
            if (fail) fail(msg); else log("Error: " + msg);
            return;
        }
        ok(d);
    });
}

void MainWindow::doLogin()
{
    QJsonObject b{{"username", m_user->text().trimmed()}, {"password", m_pass->text()}};
    m_token.clear();
    m_settings.setValue("server", m_server->text().trimmed());
    onJson(api("login", &b), [this](const QJsonDocument &d) {
        m_token = d.object()["token"].toString();
        m_username = d.object()["username"].toString();
        m_pass->clear();
        if (!m_test.enabled) { m_settings.setValue("token", m_token); m_settings.setValue("user", m_username); }
        log("Logged in as " + m_username);
        syncClock();
        if (m_test.enabled) runTestStep(); else loadRooms();
    }, [this](const QString &e) { log("Login failed: " + e); if (m_test.enabled) report(QJsonObject{{"type", "error"}, {"error", e}}); });
}

void MainWindow::doLogout()
{
    if (!m_token.isEmpty()) { QJsonObject b; QNetworkReply *r = api("logout", &b); connect(r, &QNetworkReply::finished, r, &QObject::deleteLater); }
    stopPolling(); allNotesOff();
    m_token.clear(); m_deviceId = 0; m_room = QJsonObject();
    m_settings.remove("token");
    m_rooms->clear(); m_roomLabel->setText("no room"); m_status->setText("not playing");
    log("Logged out.");
}

void MainWindow::loadRooms()
{
    onJson(api("rooms"), [this](const QJsonDocument &d) {
        m_rooms->clear();
        for (const QJsonValue &v : d.array()) {
            QJsonObject r = v.toObject();
            m_rooms->addItem(r["name"].toString() + "  [" + r["code"].toString() + "]", QJsonDocument(r).toJson(QJsonDocument::Compact));
        }
        log(QString("%1 room(s). Create one, join with a code, or enter one of yours.").arg(m_rooms->count()));
    });
}

void MainWindow::createRoom()
{
    QJsonObject b{{"name", m_newRoom->text().trimmed()}};
    onJson(api("room_create", &b), [this](const QJsonDocument &d) { enterRoom(d.object()); loadRooms(); });
}

void MainWindow::joinRoom()
{
    QJsonObject b{{"code", m_joinCode->text().trimmed()}};
    onJson(api("room_join", &b), [this](const QJsonDocument &d) { enterRoom(d.object()); loadRooms(); },
           [this](const QString &e) { log("Join failed: " + e); if (m_test.enabled) report(QJsonObject{{"type", "error"}, {"error", e}}); });
}

void MainWindow::enterRoom(const QJsonObject &room)
{
    stopPolling(); allNotesOff();
    m_room = room; m_deviceId = 0; m_stats.clear(); m_usedChannels = 0;
    m_roomLabel->setText(QString("%1   join code: %2").arg(room["name"].toString(), room["code"].toString()));
    m_status->setText("press \"Play in this room\"");
    log("Room " + room["name"].toString() + " (code " + room["code"].toString() + ")");
    if (m_test.enabled) { report(QJsonObject{{"type", "room"}, {"code", room["code"]}, {"room_id", room["room_id"]}}); runTestStep(); }
}

void MainWindow::connectDevice()
{
    if (m_room.isEmpty()) { log("Enter a room first."); return; }
    QJsonObject b{{"room_id", m_room["room_id"]}, {"device_name", m_device->text().trimmed()}, {"program", m_program->currentData().toInt()}};
    bool first = (m_deviceId == 0);
    onJson(api("device", &b), [this, first](const QJsonDocument &d) {
        QJsonObject o = d.object();
        m_deviceId = o["device_id"].toInt();
        m_settings.setValue("device", o["name"].toString());
        m_status->setText(QString("playing as \"%1\" (%2)").arg(o["name"].toString(), instrumentName(o["program"].toInt())));
        if (m_hearMe->isChecked()) {                     // my own instrument on my own channel, for hearing myself
            unsigned char pc[2] = { (unsigned char)(0xC0 | (m_channelSpin->value() - 1)), (unsigned char)o["program"].toInt() };
            m_sched.at(steadyMs(), pc, 2);
        }
        if (first) {
            m_lastId = (qint64)o["last_event_id"].toDouble();
            startPolling();
            if (!m_warmTimer) {
                m_warmTimer = new QTimer(this);
                connect(m_warmTimer, &QTimer::timeout, this, &MainWindow::warmConnections);
                m_warmTimer->start(2000);
            }
            QTimer::singleShot(1000, this, &MainWindow::warmConnections);
            refreshPlayers();
            log("Playing in the room as " + o["name"].toString());
            if (m_test.enabled) { report(QJsonObject{{"type", "device"}, {"device_id", m_deviceId}}); runTestStep(); }
        }
    });
}

// Keeps 3 connections to the server open: every ~6 s, 3 tiny requests at the same moment (the server closes a
// connection after 10-20 s without use; checked every 2 s, skipped while busy). Then a quick second or third note goes out at once on an open connection.
void MainWindow::warmConnections()
{
    if (!m_deviceId || m_token.isEmpty() || !m_parallel->isChecked()) return;
    if (steadyMs() < m_warmUntil - 3000) return;           // still warm for a while
    if (m_inflight > 0 || !m_outbox.isEmpty() || recentRequests() > 3) return;   // busy: next tick (2 s)
    auto left = std::make_shared<int>(3), ok = std::make_shared<int>(0);
    const double start = steadyMs();
    for (int i = 0; i < 3; i++) {
        QNetworkReply *r = api("time");
        QTimer::singleShot(5000, r, [r] { r->abort(); });
        connect(r, &QNetworkReply::finished, this, [this, r, left, ok, start] {
            r->deleteLater();
            if (r->error() == QNetworkReply::NoError) ++*ok;
            if (--*left == 0) {
                if (*ok == 3) m_warmUntil = start + 9000;      // before the server's idle close
                else m_warmUntil = 0;
                if (m_test.enabled) report(QJsonObject{{"type", "warm"}, {"ok", *ok}, {"ms", steadyMs() - start}});
            }
        });
    }
}

// NTP-style: the sample with the smallest round trip gives the best offset
void MainWindow::syncClock(int samplesLeft)
{
    if (samplesLeft == 8) m_bestRtt = 1e9;
    double t0 = steadyMs();
    // NTP-style: the fastest of 8 samples wins. Over the normal kept-alive connection - a fresh connection per sample
    // (round 3) put the TCP/TLS setup into every sample, which skewed the clock by one trip (60 ms on a 60 ms link):
    // the Qt app's notes then reached others that much late. A sample stuck behind a busy server worker is dropped
    // after 3 s; its replacement on a new connection is slower and so never chosen.
    QNetworkReply *r = api("time");
    QTimer::singleShot(3000, r, [r] { r->abort(); });
    connect(r, &QNetworkReply::finished, this, [this, r, t0, samplesLeft] {
        r->deleteLater();
        double t1 = steadyMs();
        double now = QJsonDocument::fromJson(r->readAll()).object()["now"].toDouble();
        if (r->error() == QNetworkReply::NoError && now > 0 && t1 - t0 < m_bestRtt) {
            m_bestRtt = t1 - t0; m_bestOffset = now - (t0 + t1) / 2;
        }
        if (samplesLeft > 1) { syncClock(samplesLeft - 1); return; }
        if (m_bestRtt < 1e9) {
            if (!m_clockSynced) log(QString("Clock synced with the server (ping %1 ms)").arg(m_bestRtt, 0, 'f', 0));
            m_offset = m_bestOffset; m_rtt = m_bestRtt; m_clockSynced = true;
            updateClockLabel();
        }
    });
}

void MainWindow::startPolling() { ++m_pollGen; poll(m_pollGen); }
void MainWindow::stopPolling()
{
    ++m_pollGen;
    if (m_pollReply) { m_pollReply->disconnect(this); m_pollReply->abort(); m_pollReply->deleteLater(); m_pollReply = nullptr; }
}

void MainWindow::poll(int gen)
{
    if (gen != m_pollGen || m_pollReply || m_token.isEmpty() || !m_deviceId) return;
    QNetworkReply *r = api("events", nullptr, {{"room_id", QString::number(m_room["room_id"].toInt())},
                                               {"after", QString::number(m_lastId)}, {"timeout", "20"},
                                               {"exclude_device", QString::number(m_deviceId)}});
    m_pollReply = r;
    QTimer::singleShot(35000, r, [r] { r->abort(); });      // the server answers within ~20 s
    connect(r, &QNetworkReply::finished, this, [this, r, gen] {
        double arrival = steadyMs();
        if (m_pollReply == r) m_pollReply = nullptr;
        r->deleteLater();
        if (gen != m_pollGen) return;
        QByteArray data = r->readAll();
        if (r->error() == QNetworkReply::NoError) {
            QJsonObject o = QJsonDocument::fromJson(data).object();
            m_lastId = std::max(m_lastId, (qint64)o["last_id"].toDouble());
            handleEvents(o["events"].toArray(), arrival);
            poll(gen);
        } else {
            int code = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            log(QString("Connection problem (%1), retrying in 1 s").arg(code ? QString::number(code) : r->errorString()));
            if (code == 401 || code == 403) return;
            QTimer::singleShot(1000, this, [this, gen] { poll(gen); });
        }
    });
}

int MainWindow::channelFor(int deviceId, PlayerStats &p)
{
    Q_UNUSED(deviceId);
    if (p.channel >= 0) return p.channel;
    for (int c = 0; c < 16; c++) {                   // a free channel, never 10 (index 9, drums)
        if (c == 9 || (m_usedChannels & (1u << c))) continue;
        m_usedChannels |= (1u << c); p.channel = c; break;
    }
    if (p.channel < 0) p.channel = 0;                // more than 15 players: share channel 1
    return p.channel;
}

void MainWindow::handleEvents(const QJsonArray &events, double arrival)
{
    const double buffer = m_buffer->value();
    // players send up to 3 requests at once, so notes can arrive out of order: handle them in the order played
    QVector<QJsonObject> evs;
    for (const QJsonValue &v : events) evs.push_back(v.toObject());
    std::stable_sort(evs.begin(), evs.end(), [](const QJsonObject &a, const QJsonObject &b) { return a["t"].toDouble() < b["t"].toDouble(); });
    for (const QJsonObject &e : evs) {
        int dev = e["device_id"].toInt();
        QString who = e["username"].toString() + "/" + e["device_name"].toString();
        if (e["type"].toString() == "wav") {
            QListWidgetItem *it = new QListWidgetItem(QString("%1: %2 (%3 KB)").arg(who, e["filename"].toString()).arg(e["size"].toInt() / 1024));
            it->setData(Qt::UserRole, e["url"].toString());
            m_wavList->insertItem(0, it);
            log(who + " shared " + e["filename"].toString());
            continue;
        }
        if (e["type"].toString() != "midi") continue;
        PlayerStats &p = m_stats[dev];
        p.username = e["username"].toString(); p.device = e["device_name"].toString();
        unsigned char m[3] = { (unsigned char)e["status"].toInt(), (unsigned char)e["data1"].toInt(), (unsigned char)e["data2"].toInt() };
        int len = midiio::channelMessageLength(m[0]);
        if (!len) continue;
        double t = e["t"].toDouble();
        double delay = (arrival + m_offset) - t;            // played there -> arrived here (server clock)
        p.delays.push_back(delay); if (p.delays.size() > 60) p.delays.pop_front();
        p.notes++; p.lastNote = arrival;
        double due = t - m_offset + buffer;                 // when to play it, on our clock
        // before the first clock sync (notes right after logging in) the time stamps can't be mapped to our clock:
        // that scheduled them hours ahead and they never played. Play at arrival + buffer until synced.
        if (!m_clockSynced || due > arrival + buffer + 5000) due = arrival + buffer;
        bool late = due < arrival;
        // Late notes: playing them now turns a network hiccup into a burst of fast notes that cut each other
        // off. A note-on later than the tolerance is skipped (and later its note-off); a note-off whose
        // note-on DID play always goes out (no hanging notes); controllers, pedal, instrument always apply.
        const int hi = m[0] & 0xF0, sch = m[0] & 0x0F, key = m[1] & 0x7F;
        const bool isOn = hi == 0x90 && m[2] > 0, isOff = hi == 0x80 || (hi == 0x90 && m[2] == 0);
        const bool tooLate = m_dropLate->isChecked() && arrival - due > m_lateTol->value();
        bool drop = false;
        double pairedOffT = -1;                             // a held note-off that belongs to this note-on
        if (isOn) {
            p.droppedOn[sch][key] = tooLate;
            drop = tooLate;
            double po = p.pendingOff[sch][key];
            if (po > 0) {                                   // a note-off arrived before this note-on
                if (po >= t && !tooLate) pairedOffT = po;   // it is this note's off: schedule both
                p.pendingOff[sch][key] = 0;                 // (dropped note-on: its early off goes too)
            }
            if (!tooLate && pairedOffT < 0) p.sounding[sch][key] = true;
        } else if (isOff) {
            if (p.droppedOn[sch][key]) { drop = true; p.droppedOn[sch][key] = false; }   // its note-on never sounded
            else if (p.sounding[sch][key]) p.sounding[sch][key] = false;                // normal case
            else {                                          // no note-on yet: hold it until the note-on arrives
                p.pendingOff[sch][key] = t;
                QTimer::singleShot(30000, this, [this, dev, sch, key, t] {  // never came: nothing to stop
                    auto it = m_stats.find(dev);
                    if (it != m_stats.end() && it->second.pendingOff[sch][key] == t) it->second.pendingOff[sch][key] = 0; });
                continue;
            }
        } else if (hi == 0xA0) {
            drop = p.droppedOn[sch][key];
        }
        if (drop) {
            if (isOn) p.dropped++;
            if (m_test.enabled)
                report(QJsonObject{{"type", "dropped"}, {"status", m[0]}, {"data1", m[1]}, {"late_by", arrival - due}});
            if (isOn) {
                if (m_events->count() > 400) delete m_events->takeItem(m_events->count() - 1);
                m_events->insertItem(0, QString("%1  note %2 DROPPED (%3 ms late)").arg(who).arg(key).arg(arrival - due, 0, 'f', 0));
            }
            continue;
        }
        if (late) { p.late++; due = arrival; }

        int program = e["program"].toInt();
        if ((m[0] & 0xF0) == 0xC0) program = m[1];
        if (m_ownChannels->isChecked() && (m[0] & 0x0F) != 9) {
            int ch = channelFor(dev, p);
            if (program != p.program || (m[0] & 0xF0) == 0xC0 || p.notes == 1) {   // set this player's instrument
                p.program = program;
                unsigned char pc[2] = { (unsigned char)(0xC0 | ch), (unsigned char)program };
                m_sched.at(due - 0.01, pc, 2);
            }
            m[0] = (unsigned char)((m[0] & 0xF0) | ch);
            if ((m[0] & 0xF0) == 0xC0) continue;            // program change already sent above
        } else {
            p.program = program;
        }
        m_sched.at(due, m, len);
        if (pairedOffT > 0) {                               // the note-off that overtook it, at its own time
            unsigned char off[3] = { (unsigned char)(0x80 | (m[0] & 0x0F)), m[1], 0 };
            m_sched.at(std::max({arrival, pairedOffT - m_offset + buffer, due + 1}), off, 3);
        }
        if (m_events->count() > 400) delete m_events->takeItem(m_events->count() - 1);
        m_events->insertItem(0, QString("%1  %2 %3 %4   delay %5 ms%6").arg(who).arg(m[0], 2, 16, QLatin1Char('0'))
                                    .arg(m[1]).arg(m[2]).arg(delay, 0, 'f', 0).arg(late ? "  LATE" : ""));
        if (m_test.enabled)
            report(QJsonObject{{"type", "midi"}, {"from", e["device_name"]}, {"status", e["status"]}, {"data1", m[1]}, {"data2", m[2]},
                               {"delay", delay}, {"late", late}, {"t", t}, {"due_in", due - arrival}});
    }
}

// auto buffer: just above the delay 90% of the active players' notes arrive within (+20 ms margin);
// goes up at once, comes down slowly so the timing does not jump around
void MainWindow::autoBuffer()
{
    if (!m_autoBuf->isChecked()) return;
    double now = steadyMs(), need = -1;
    for (auto &s : m_stats) {
        PlayerStats &p = s.second;
        if (now - p.lastNote > 20000 || p.delays.size() < 5) continue;
        std::vector<double> d(p.delays.begin(), p.delays.end());
        std::sort(d.begin(), d.end());
        need = std::max(need, d[(size_t)(d.size() * 0.9)]);
    }
    if (need < 0) return;
    // at most 400 ms: a server stall of seconds used to push it to 1000 ms, and everything stayed late for ~a minute
    // while it came back down (you'd rather miss a note than hear everything late)
    int target = std::min(400, std::max(0, (int)(std::ceil((need + 20) / 10.0) * 10)));
    int cur = m_buffer->value();
    if (target > cur) m_buffer->setValue(target);
    else if (target < cur - 30) m_buffer->setValue(cur - 10);
}

static double medianOf(std::deque<double> d)
{
    if (d.empty()) return -1;
    std::sort(d.begin(), d.end());
    return d[d.size() / 2];
}

void MainWindow::updateClockLabel()
{
    QString t = QString("your ping to the server: %1 ms").arg(m_rtt, 0, 'f', 0);
    double sd = medianOf(m_sendDelays);
    if (sd >= 0) t += QString("  ·  your notes reach the server in %1 ms").arg(sd, 0, 'f', 0);
    m_clockLabel->setText(t);
}

void MainWindow::refreshPlayers()
{
    if (m_token.isEmpty() || m_room.isEmpty()) return;
    onJson(api("devices", nullptr, {{"room_id", QString::number(m_room["room_id"].toInt())}}), [this](const QJsonDocument &d) {
        QJsonArray a = d.array();
        m_players->setRowCount(a.size());
        int row = 0;
        for (const QJsonValue &v : a) {
            QJsonObject o = v.toObject();
            int dev = o["device_id"].toInt();
            bool me = dev == m_deviceId;
            auto it = m_stats.find(dev);
            double med = it != m_stats.end() ? medianOf(it->second.delays) : -1;
            QStringList cells = { o["username"].toString(), o["name"].toString() + (me ? " (you)" : ""), instrumentName(o["program"].toInt()),
                                  me ? "-" : med < 0 ? "no notes yet" : QString("%1 ms").arg(med, 0, 'f', 0),
                                  me || it == m_stats.end() ? "" : QString("%1 / %2").arg(it->second.late).arg(it->second.dropped) };
            for (int c = 0; c < 5; c++) {
                QTableWidgetItem *item = new QTableWidgetItem(cells[c]);
                if (c == 3 && med >= 0 && !me) item->setForeground(med < 60 ? QColor(0, 140, 0) : med < 120 ? QColor(180, 120, 0) : QColor(200, 0, 0));
                m_players->setItem(row, c, item);
            }
            row++;
        }
        m_players->resizeColumnsToContents();
    }, [](const QString &) {});
}

// ------------------------------------------------------------------------------------------- MIDI
bool MainWindow::event(QEvent *e)
{
    if (e->type() == MidiInputEventType) {
        MidiInputEvent *me = static_cast<MidiInputEvent *>(e);
        sendMidi(me->m, me->len, me->when);
        return true;
    }
    return QWidget::event(e);
}

void MainWindow::sendMidi(const unsigned char *m, int len, double whenSteady)
{
    if (m_hearMe->isChecked()) m_sched.at(steadyMs(), m, len);
    if (!m_deviceId) return;
    QJsonObject ev{{"status", m[0]}, {"data1", len > 1 ? m[1] : 0}, {"data2", len > 2 ? m[2] : 0}, {"t", whenSteady + m_offset}};
    m_outbox.append(ev);
    flushOutbox();
}

// Up to 3 sends at once, so a second key doesn't wait a round trip for the first - but only
//  - while 3 connections are already open (warmConnections): a parallel request with no open connection free needs
//    a NEW one, TCP + TLS handshake, measured on timepay.ca 750 ms instead of 174 ms (round 6's mistake), and
//  - while this app made fewer than 3 requests in the last second: shared hosting slows down an address that makes
//    more than ~7 PHP requests a second (timepay.ca: 6/s fine, 12/s up to 4 s late), and the app, a browser on the
//    same internet connection and their listening all count.
// Otherwise one at a time, and whatever piles up meanwhile goes out together.
void MainWindow::flushOutbox()
{
    const bool parallelOk = m_parallel->isChecked() && steadyMs() < m_warmUntil && recentRequests() < 3;
    if (m_inflight >= (parallelOk ? 3 : 1) || m_outbox.isEmpty() || !m_deviceId) return;
    QJsonArray batch;
    while (!m_outbox.isEmpty() && batch.size() < 64) { batch.append(m_outbox.first()); m_outbox.removeFirst(); }
    m_inflight++;
    const double firstT = batch.first().toObject()["t"].toDouble();
    // The notes travel in the URL and the POST has NO body. Qt writes a request's headers and its body separately and
    // never turns off Nagle's algorithm, so every POST with a body waited ~40 ms for the server's delayed ACK before
    // the body left (measured: 42.9 ms per send on a local server, 0.6 ms in one piece) - which made the Qt -> others
    // direction lag while browsers (one write) were instant. Headers-only requests go out in one write.
    QStringList ev;
    for (const QJsonValue &v : batch) {
        QJsonObject o = v.toObject();
        ev << QString("%1:%2:%3:%4").arg(o["status"].toInt()).arg(o["data1"].toInt()).arg(o["data2"].toInt())
                  .arg(o["t"].toDouble() - firstT, 0, 'f', 1);
    }
    QNetworkReply *r;
    if (m_urlSend) {
        QNetworkRequest req(urlFor("midi", {{"device_id", QString::number(m_deviceId)}, {"t0", QString::number(firstT, 'f', 1)},
                                            {"ev", ev.join(',')}}));
        req.setRawHeader("Authorization", "Bearer " + m_token.toUtf8());
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");
        req.setAttribute(MUSICA_HTTP2_ATTR, false);
        m_reqTimes.push_back(steadyMs());
        r = m_net->post(req, QByteArray());
    } else {                                             // an older index.php on the server: JSON body as before
        QJsonObject b{{"device_id", m_deviceId}, {"events", batch}};
        r = api("midi", &b);
    }
    const bool viaUrl = m_urlSend;
    const double sentAt = steadyMs(); const int parallel = m_inflight; const bool warm = steadyMs() < m_warmUntil;
    if (m_test.enabled)
        connect(r, &QNetworkReply::finished, this, [this, sentAt, parallel, warm] {
            report(QJsonObject{{"type", "sendrtt"}, {"rtt", steadyMs() - sentAt}, {"parallel", parallel}, {"warm", warm}, {"start", sentAt}}); });
    onJson(r, [this, firstT](const QJsonDocument &d) {
        // the server says when it got them: how long your notes take from your keyboard to the server
        double now = d.object()["now"].toDouble();
        if (now > 0 && m_clockSynced) {
            m_sendDelays.push_back(now - firstT); if (m_sendDelays.size() > 20) m_sendDelays.pop_front();
            updateClockLabel();
            if (m_test.enabled) report(QJsonObject{{"type", "sent"}, {"to_server", now - firstT}});
        }
        m_inflight--; flushOutbox(); },
           [this, batch, viaUrl](const QString &e) {
               m_inflight--;
               // an index.php that predates the URL form reads device_id and the notes only from a body:
               // it answers "device not found" or "invalid MIDI" -> switch to the body form and resend
               if (viaUrl && (e.contains("invalid MIDI") || e.contains("device not found"))) {
                   m_urlSend = false;
                   log("The server's index.php is older: sending notes the old way (update index.php for faster sending)");
                   for (int i = batch.size() - 1; i >= 0; i--) m_outbox.prepend(batch.at(i));   // resend this batch
               } else {
                   log("Send failed: " + e);
               }
               flushOutbox(); });
}

void MainWindow::refreshMidiPorts()
{
    m_in->clear(); m_out->clear();
    m_in->addItem("(no MIDI input)", -1);
    m_out->addItem("(no MIDI output)", -1);
    std::vector<std::string> ins = midiio::inputs(), outs = midiio::outputs();
    for (size_t i = 0; i < ins.size(); i++) m_in->addItem(QString::fromStdString(ins[i]), (int)i);
    for (size_t i = 0; i < outs.size(); i++) m_out->addItem(QString::fromStdString(outs[i]), (int)i);
    log(QString("MIDI: %1 input(s), %2 output(s). Pick them from the lists.").arg(ins.size()).arg(outs.size()));
}

void MainWindow::openInput()
{
    m_midiIn.close();
    int idx = m_in->currentData().toInt();
    if (idx < 0) return;
    std::string err;
    bool ok = m_midiIn.open(idx, [this](const unsigned char *m, int len) {
        QCoreApplication::postEvent(this, new MidiInputEvent(m, len, steadyMs()));   // driver thread -> GUI thread
    }, &err);
    log(ok ? "MIDI input: " + m_in->currentText() : "MIDI input failed: " + QString::fromStdString(err));
    if (ok && !m_hearMe->isChecked())
        log("To hear your own keyboard through this app, tick \"hear myself\" (leave it off if the keyboard makes its own sound)");
}

void MainWindow::openOutput()
{
    allNotesOff();
    int idx = m_out->currentData().toInt();
    bool ok = false;
    {
        std::lock_guard<std::mutex> l(m_outMu);
        m_midiOut.close();
        if (idx < 0) return;
        std::string err;
        ok = m_midiOut.open(idx, &err);
        log(ok ? "MIDI output: " + m_out->currentText() : "MIDI output failed: " + QString::fromStdString(err));
        m_usedChannels = 0;
        for (auto &s : m_stats) s.second.channel = -1, s.second.notes = 0;   // instruments are sent again
    }
    // no automatic switch (it silenced the built-in synth when a keyboard was picked as output too): just say how
    if (ok && m_playThrough->currentIndex() == 0)
        log("MIDI output selected, but \"play through\" is \"built-in synth\": set it to \"MIDI output only\" or \"both\" to use it");
}

// runs on the timing thread at the planned moment
void MainWindow::output(const TimedMsg &m, double late)
{
    if (m_routeMidi) { std::lock_guard<std::mutex> l(m_outMu); m_midiOut.send(m.b, m.len); m_midiOutMsgs++; }
    if (m_useSynth) { m_synth->midi(m.b, m.len); m_synthMsgs++; }
    if (m_test.enabled)
        report(QJsonObject{{"type", "played"}, {"status", m.b[0]}, {"data1", m.b[1]}, {"due", m.due + m_offset}, {"jitter", late}});
}

void MainWindow::allNotesOff()
{
    std::lock_guard<std::mutex> l(m_outMu);
    m_sched.clear();
    for (int c = 0; c < 16; c++) { unsigned char m[3] = { (unsigned char)(0xB0 | c), 123, 0 }; m_midiOut.send(m, 3); }
    if (m_synth) m_synth->allNotesOff();
}

// ------------------------------------------------------------------------------------------- built-in synth
QString MainWindow::findSoundFont() const
{
    // next to the program; on a Mac inside the app (Contents/Resources) and next to the .app (the program itself
    // sits in musica.app/Contents/MacOS, and Finder starts it with the current folder "/"); the build folder's
    // parent (= the project folder when building in build/ or debug/release); the current folder
    const QString app = QCoreApplication::applicationDirPath();
    QStringList dirs = { app };
#ifdef Q_OS_MAC
    dirs << app + "/../Resources" << app + "/../../..";
#endif
    dirs << app + "/.." << QDir::currentPath();
    for (const QString &d : dirs) {
        QDir dir(d);
        QStringList found = dir.entryList({"*.sf3", "*.sf2"}, QDir::Files, QDir::Size);   // biggest first = most instruments
        if (!found.isEmpty()) return dir.absoluteFilePath(found.first());
    }
    return QString();
}

// SoundFont ticked + a file: load it; unticked or no file: the simple built-in tones
void MainWindow::applySoundSource()
{
    loadSoundFont(m_useSf->isChecked() ? m_sfPath->text().trimmed() : QString());
}

void MainWindow::loadSoundFont(const QString &path)
{
    if (path.isEmpty()) {                               // field cleared: simple built-in tones instead
        if (m_synth->soundFont().isEmpty()) return;
        m_synth->unloadSoundFont();
        if (m_sfPath->text().trimmed().isEmpty()) m_settings.remove("soundfont");
        log("No SoundFont: playing simple built-in tones");
        m_synthStatus->setText((m_useSynth ? "synth playing: " + m_audioInfo : QString("synth: ready"))
                               + "  |  no SoundFont: simple built-in tones - choose a .sf2/.sf3 for real instruments");
        return;
    }
    if (path == m_synth->soundFont()) return;
    m_synthStatus->setText("synth: loading " + QFileInfo(path).fileName() + " ...");
    // a big SoundFont takes seconds to load: done in the background, playing continues meanwhile
    m_synth->loadSoundFontAsync(path, [this, path](bool ok, QString err, int n) {
        QMetaObject::invokeMethod(this, [this, path, ok, err, n] {
            if (ok) {
                m_settings.setValue("soundfont", path);
                log(QString("SoundFont %1: %2 instrument(s)%3").arg(QFileInfo(path).fileName()).arg(n)
                        .arg(n < 16 ? " - for a different instrument per player use a General MIDI SoundFont" : ""));
            } else {
                log("SoundFont: " + err);
            }
            m_synthStatus->setText((m_useSynth ? "synth playing: " + m_audioInfo : QString("synth: ") + (ok ? "SoundFont loaded" : err))
                                   + (ok ? QString("  |  %1 (%2 instruments)").arg(QFileInfo(path).fileName()).arg(n) : QString()));
        }, Qt::QueuedConnection);
    });
}

void MainWindow::startSynth()
{
    m_useSynth = false;
    m_audio->stop();
    m_synth->allNotesOff();
    if (!m_synthOn->isChecked()) { m_synthStatus->setText("built-in synth off: notes go to the MIDI output only"); return; }
    // no SoundFont: the synth plays simple built-in tones, so there is always sound
    applySoundSource();                                  // SoundFont in the background, or the simple tones
    if (m_synthStatus->text().startsWith("synth off")) m_synthStatus->setText("synth: starting audio...");
    QPointer<QLabel> label = m_synthStatus;
    m_audio->start(m_audioBuf->value(), [this, label](bool ok, QString msg) {
        QMetaObject::invokeMethod(this, [this, label, ok, msg] {        // back to the GUI thread
            if (ok) { m_useSynth = true; m_audioInfo = msg; }
            QString tones = m_synth->usingSimpleTones() && !label->text().contains("loading")
                                ? "  |  no SoundFont: simple built-in tones - choose a .sf2/.sf3 for real instruments" : QString();
            if (label && !label->text().contains("loading")) label->setText((ok ? "synth playing: " + msg : "synth: " + msg) + tones);
            log(ok ? "Synth on: " + msg : "Synth: " + msg);
        }, Qt::QueuedConnection);
    });
}

// ------------------------------------------------------------------------------------------- WAV
void MainWindow::uploadWav()
{
    QString path = m_wavFile->text().trimmed();
    if (path.isEmpty() || !QFile::exists(path)) { log("Choose a WAV file first."); return; }
    if (!m_deviceId) { log("Press \"Play in this room\" first."); return; }
    QFile *file = new QFile(path);
    if (!file->open(QIODevice::ReadOnly)) { delete file; log("Cannot open the file."); return; }
    QHttpMultiPart *mp = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    QHttpPart dev; dev.setHeader(QNetworkRequest::ContentDispositionHeader, QVariant("form-data; name=\"device_id\""));
    dev.setBody(QByteArray::number(m_deviceId));
    QHttpPart fp;
    fp.setHeader(QNetworkRequest::ContentTypeHeader, QVariant("audio/wav"));
    fp.setHeader(QNetworkRequest::ContentDispositionHeader,
                 QVariant(QString("form-data; name=\"file\"; filename=\"%1\"").arg(QFileInfo(path).fileName().replace('"', '_'))));
    fp.setBodyDevice(file); file->setParent(mp);
    mp->append(dev); mp->append(fp);
    QNetworkRequest req(urlFor("wav"));
    req.setRawHeader("Authorization", "Bearer " + m_token.toUtf8());
    QNetworkReply *r = m_net->post(req, mp);
    mp->setParent(r);
    onJson(r, [this](const QJsonDocument &d) {
        QJsonObject o = d.object();
        QListWidgetItem *it = new QListWidgetItem(QString("you: %1 (%2 KB)").arg(o["filename"].toString()).arg(o["size"].toInt() / 1024));
        it->setData(Qt::UserRole, o["url"].toString());
        m_wavList->insertItem(0, it);
        log("WAV shared.");
    });
}

void MainWindow::playSelectedWav()
{
    QListWidgetItem *it = m_wavList->currentItem();
    if (!it) { log("Select a WAV first."); return; }
    QString link = it->data(Qt::UserRole).toString();        // "?action=wav_file&id=..&exp=..&sig=.." (signed, no token)
    QUrl u(m_server->text().trimmed());
    u.setQuery(link.mid(1));
    m_player->stop();
    m_player->setMedia(u);
    m_player->play();
}

// ------------------------------------------------------------------------------------------- misc
void MainWindow::log(const QString &s)
{
    m_logBox->appendPlainText(QDateTime::currentDateTime().toString("hh:mm:ss  ") + s);
    if (m_test.enabled) report(QJsonObject{{"type", "log"}, {"text", s}});
}

void MainWindow::report(const QJsonObject &o)
{
    std::lock_guard<std::mutex> l(m_reportMu);
    if (!m_reportFile.isOpen()) return;
    QJsonObject x = o; x["at"] = steadyMs() + m_offset;
    m_reportFile.write(QJsonDocument(x).toJson(QJsonDocument::Compact) + "\n");
    m_reportFile.flush();
}

// test mode: login -> join/create -> device -> (play N notes) ; the window does the same steps as the buttons
void MainWindow::runTestStep()
{
    switch (m_testStep++) {
    case 0: doLogin(); break;
    case 1:
        if (!m_test.join.isEmpty()) { m_joinCode->setText(m_test.join); joinRoom(); }
        else { m_newRoom->setText(m_test.create); createRoom(); }
        break;
    case 2: connectDevice(); break;
    case 3:
        QTimer::singleShot(1500, this, [this] {           // let the clock sync settle
            for (int i = 0; i < m_test.play; i++) {
                QTimer::singleShot(i * m_test.playgap, this, [this, i] {
                    unsigned char on[3] = {0x90, (unsigned char)(48 + i % 24), 100};
                    sendMidi(on, 3, steadyMs());
                    QTimer::singleShot(80, this, [this, i] { unsigned char off[3] = {0x80, (unsigned char)(48 + i % 24), 0}; sendMidi(off, 3, steadyMs()); });
                    if (m_test.chordgap > 0)                    // a second key shortly after (two-key tap)
                        QTimer::singleShot(m_test.chordgap, this, [this, i] {
                            unsigned char on2[3] = {0x90, (unsigned char)(80 + i % 24), 100};
                            sendMidi(on2, 3, steadyMs());
                            QTimer::singleShot(80, this, [this, i] { unsigned char off2[3] = {0x80, (unsigned char)(80 + i % 24), 0}; sendMidi(off2, 3, steadyMs()); });
                        });
                });
            }
        });
        break;
    default: break;
    }
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QApplication::setApplicationName("PHP-musica");
    QCommandLineParser cl;
    cl.addHelpOption();
    for (const char *o : {"server", "user", "password", "join", "create", "device", "program", "buffer", "play", "seconds", "report", "screenshot", "soundfont", "drop", "tolerance", "autobuffer", "playthrough", "usesf", "testsound", "playgap", "chordgap", "parallel"})
        cl.addOption(QCommandLineOption(o, QString("test mode: ") + o, "value"));
    cl.process(app);
    TestOptions t;
    if (cl.isSet("server")) {
        t.enabled = true;
        t.server = cl.value("server"); t.user = cl.value("user"); t.password = cl.value("password");
        t.join = cl.value("join"); t.create = cl.value("create"); t.device = cl.value("device");
        t.report = cl.value("report"); t.screenshot = cl.value("screenshot"); t.soundfont = cl.value("soundfont");
        if (cl.isSet("program")) t.program = cl.value("program").toInt();
        if (cl.isSet("buffer")) t.buffer = cl.value("buffer").toInt();
        if (cl.isSet("play")) t.play = cl.value("play").toInt();
        if (cl.isSet("seconds")) t.seconds = cl.value("seconds").toInt();
        if (cl.isSet("drop")) t.drop = cl.value("drop").toInt();
        if (cl.isSet("tolerance")) t.tolerance = cl.value("tolerance").toInt();
        if (cl.isSet("autobuffer")) t.autobuffer = cl.value("autobuffer").toInt();
        if (cl.isSet("playthrough")) t.playthrough = cl.value("playthrough").toInt();
        if (cl.isSet("usesf")) t.usesf = cl.value("usesf").toInt();
        if (cl.isSet("testsound")) t.testsound = cl.value("testsound").toInt();
        if (cl.isSet("playgap")) t.playgap = cl.value("playgap").toInt();
        if (cl.isSet("chordgap")) t.chordgap = cl.value("chordgap").toInt();
        if (cl.isSet("parallel")) t.parallel = cl.value("parallel").toInt();
    }
    MainWindow w(t);
    w.show();
    return app.exec();
}
