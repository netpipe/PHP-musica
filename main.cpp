/*
    MidiRelayClient.cpp

    Single-file Qt 5.12 C++ client for midi_relay.php.

    Features:
        - Login/register against PHP relay.
        - Create/connect a relay device.
        - Send MIDI events.
        - Long-poll incoming MIDI/WAV events.
        - Upload WAV files.
        - Play received WAV files.
        - Windows-only local MIDI input/output using WinMM.

    Example compile on Linux:
        g++ -std=c++11 -fPIC MidiRelayClient.cpp \
            $(pkg-config --cflags --libs Qt5Widgets Qt5Network Qt5Multimedia) \
            -o MidiRelayClient

    Example compile on Windows MinGW:
        g++ -std=c++11 -fPIC MidiRelayClient.cpp \
            $(pkg-config --cflags --libs Qt5Widgets Qt5Network Qt5Multimedia) \
            -lwinmm -o MidiRelayClient.exe
*/

#include <QApplication>
#include <QWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QComboBox>
#include <QSpinBox>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QFileDialog>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QHttpMultiPart>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QTimer>
#include <QDateTime>
#include <QUrl>
#include <QUrlQuery>
#include <QMediaPlayer>
#include <QMediaContent>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QRandomGenerator>
#include <QEvent>
#include <QCoreApplication>
#include <QPair>
#include <QVector>
#include <QString>
#include <QByteArray>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>
#ifdef _MSC_VER
#pragma comment(lib, "winmm.lib")
#endif
#endif

static const QEvent::Type MidiInputEventType = static_cast<QEvent::Type>(QEvent::User + 1);

class MidiInputEvent : public QEvent
{
public:
    int status;
    int data1;
    int data2;

    MidiInputEvent(int s, int d1, int d2)
        : QEvent(MidiInputEventType),
          status(s),
          data1(d1),
          data2(d2)
    {
    }
};

class MainWindow : public QWidget
{
public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow();

protected:
    bool event(QEvent *e) override;

private:
    QUrl buildUrl(const QString &action,
                  const QVector<QPair<QString, QString>> &extra = QVector<QPair<QString, QString>>());

    QJsonObject parseJsonReply(QNetworkReply *reply);

    void log(const QString &msg);
    void addEvent(const QString &msg);

    void doLogin();
    void doConnectDevice();

    void startPolling();
    void stopPolling();
    void schedulePoll(int generation);
    void processEvents(const QJsonArray &events);

    void sendMidiToServer(int status, int data1, int data2);
    void sendTestNote(bool noteOn);

    void browseWav();
    void uploadWav();
    void playSelectedWav();

    void refreshLocalDevices();
    void openLocalInput();
    void openLocalOutput();
    void closeLocalInput();
    void closeLocalOutput();
    void sendLocalOutput(int status, int data1, int data2);

#ifdef Q_OS_WIN
    static void CALLBACK midiInCallback(HMIDIIN hMidiIn,
                                        UINT wMsg,
                                        DWORD_PTR dwInstance,
                                        DWORD_PTR dwParam1,
                                        DWORD_PTR dwParam2);
#endif

private:
    QNetworkAccessManager *m_net = nullptr;
    QMediaPlayer *m_player = nullptr;

    QLineEdit *m_serverEdit = nullptr;
    QLineEdit *m_userEdit = nullptr;
    QLineEdit *m_passEdit = nullptr;
    QPushButton *m_loginBtn = nullptr;

    QLineEdit *m_deviceEdit = nullptr;
    QPushButton *m_deviceBtn = nullptr;
    QLabel *m_deviceStatus = nullptr;

    QComboBox *m_inCombo = nullptr;
    QComboBox *m_outCombo = nullptr;
    QPushButton *m_refreshMidiBtn = nullptr;
    QPushButton *m_openInBtn = nullptr;
    QPushButton *m_openOutBtn = nullptr;

    QSpinBox *m_channelSpin = nullptr;
    QSpinBox *m_noteSpin = nullptr;
    QSpinBox *m_velSpin = nullptr;
    QPushButton *m_noteOnBtn = nullptr;
    QPushButton *m_noteOffBtn = nullptr;

    QLineEdit *m_wavFileEdit = nullptr;
    QPushButton *m_browseBtn = nullptr;
    QPushButton *m_uploadBtn = nullptr;
    QPushButton *m_playBtn = nullptr;

    QListWidget *m_eventList = nullptr;
    QListWidget *m_wavList = nullptr;
    QPlainTextEdit *m_log = nullptr;

    QString m_token;
    int m_userId = 0;
    int m_deviceId = 0;
    qint64 m_lastEventId = 0;

    QNetworkReply *m_pollReply = nullptr;
    int m_pollGeneration = 0;

#ifdef Q_OS_WIN
    HMIDIIN m_in = nullptr;
    HMIDIOUT m_out = nullptr;
#endif
};

MainWindow::MainWindow(QWidget *parent)
    : QWidget(parent)
{
    m_net = new QNetworkAccessManager(this);
    m_player = new QMediaPlayer(this);

    m_serverEdit = new QLineEdit("http://127.0.0.1/midi_relay.php", this);
    m_userEdit = new QLineEdit("user1", this);
    m_passEdit = new QLineEdit(this);
    m_passEdit->setEchoMode(QLineEdit::Password);
    m_loginBtn = new QPushButton("Login / Register", this);

    m_deviceEdit = new QLineEdit(
        QString("qt-%1").arg(QRandomGenerator::global()->bounded(9000) + 1000),
        this
    );

    m_deviceBtn = new QPushButton("Connect device", this);
    m_deviceBtn->setEnabled(false);

    m_deviceStatus = new QLabel("Not connected", this);

    m_inCombo = new QComboBox(this);
    m_outCombo = new QComboBox(this);
    m_refreshMidiBtn = new QPushButton("Refresh MIDI", this);
    m_openInBtn = new QPushButton("Open In", this);
    m_openOutBtn = new QPushButton("Open Out", this);

    m_channelSpin = new QSpinBox(this);
    m_channelSpin->setRange(1, 16);
    m_channelSpin->setValue(1);

    m_noteSpin = new QSpinBox(this);
    m_noteSpin->setRange(0, 127);
    m_noteSpin->setValue(60);

    m_velSpin = new QSpinBox(this);
    m_velSpin->setRange(0, 127);
    m_velSpin->setValue(100);

    m_noteOnBtn = new QPushButton("Note On", this);
    m_noteOffBtn = new QPushButton("Note Off", this);

    m_wavFileEdit = new QLineEdit(this);
    m_browseBtn = new QPushButton("...", this);
    m_uploadBtn = new QPushButton("Upload WAV", this);
    m_playBtn = new QPushButton("Play selected WAV", this);

    m_eventList = new QListWidget(this);
    m_wavList = new QListWidget(this);
    m_log = new QPlainTextEdit(this);
    m_log->setReadOnly(true);

    QVBoxLayout *mainLayout = new QVBoxLayout(this);

    QFormLayout *connLayout = new QFormLayout;
    connLayout->addRow("Server URL", m_serverEdit);
    connLayout->addRow("Username", m_userEdit);
    connLayout->addRow("Password", m_passEdit);
    connLayout->addRow("", m_loginBtn);
    connLayout->addRow("Device name", m_deviceEdit);
    connLayout->addRow("", m_deviceBtn);
    connLayout->addRow("Device status", m_deviceStatus);
    mainLayout->addLayout(connLayout);

    QHBoxLayout *midiRow = new QHBoxLayout;
    midiRow->addWidget(new QLabel("Input", this));
    midiRow->addWidget(m_inCombo);
    midiRow->addWidget(m_openInBtn);
    midiRow->addWidget(new QLabel("Output", this));
    midiRow->addWidget(m_outCombo);
    midiRow->addWidget(m_openOutBtn);
    midiRow->addWidget(m_refreshMidiBtn);
    midiRow->addStretch(1);
    mainLayout->addLayout(midiRow);

    QHBoxLayout *sendRow = new QHBoxLayout;
    sendRow->addWidget(new QLabel("Channel", this));
    sendRow->addWidget(m_channelSpin);
    sendRow->addWidget(new QLabel("Note", this));
    sendRow->addWidget(m_noteSpin);
    sendRow->addWidget(new QLabel("Velocity", this));
    sendRow->addWidget(m_velSpin);
    sendRow->addWidget(m_noteOnBtn);
    sendRow->addWidget(m_noteOffBtn);
    sendRow->addStretch(1);
    mainLayout->addLayout(sendRow);

    QHBoxLayout *wavRow = new QHBoxLayout;
    wavRow->addWidget(new QLabel("WAV file", this));
    wavRow->addWidget(m_wavFileEdit);
    wavRow->addWidget(m_browseBtn);
    wavRow->addWidget(m_uploadBtn);
    wavRow->addStretch(1);
    mainLayout->addLayout(wavRow);

    QHBoxLayout *playRow = new QHBoxLayout;
    playRow->addWidget(m_playBtn);
    playRow->addStretch(1);
    mainLayout->addLayout(playRow);

    mainLayout->addWidget(new QLabel("Events", this));
    mainLayout->addWidget(m_eventList);

    mainLayout->addWidget(new QLabel("Received WAVs", this));
    mainLayout->addWidget(m_wavList);

    mainLayout->addWidget(new QLabel("Log", this));
    mainLayout->addWidget(m_log);

    connect(m_loginBtn, &QPushButton::clicked, this, [this] {
        doLogin();
    });

    connect(m_deviceBtn, &QPushButton::clicked, this, [this] {
        doConnectDevice();
    });

    connect(m_refreshMidiBtn, &QPushButton::clicked, this, [this] {
        refreshLocalDevices();
    });

    connect(m_openInBtn, &QPushButton::clicked, this, [this] {
        openLocalInput();
    });

    connect(m_openOutBtn, &QPushButton::clicked, this, [this] {
        openLocalOutput();
    });

    connect(m_noteOnBtn, &QPushButton::clicked, this, [this] {
        sendTestNote(true);
    });

    connect(m_noteOffBtn, &QPushButton::clicked, this, [this] {
        sendTestNote(false);
    });

    connect(m_browseBtn, &QPushButton::clicked, this, [this] {
        browseWav();
    });

    connect(m_uploadBtn, &QPushButton::clicked, this, [this] {
        uploadWav();
    });

    connect(m_playBtn, &QPushButton::clicked, this, [this] {
        playSelectedWav();
    });

    connect(m_player, QOverload<QMediaPlayer::Error>::of(&QMediaPlayer::error),
            this, [this](QMediaPlayer::Error e) {
        if (e != QMediaPlayer::NoError) {
            log("Media player error");
        }
    });

    refreshLocalDevices();
    log("Ready. Set server URL, login/register, then connect device.");

    resize(1000, 800);
}

MainWindow::~MainWindow()
{
    stopPolling();
    closeLocalInput();
    closeLocalOutput();
}

bool MainWindow::event(QEvent *e)
{
    if (e->type() == MidiInputEventType) {
        MidiInputEvent *me = static_cast<MidiInputEvent *>(e);

        addEvent(QString("Local MIDI -> 0x%1 %2 %3")
                     .arg(me->status, 2, 16, QLatin1Char('0'))
                     .arg(me->data1)
                     .arg(me->data2));

        sendMidiToServer(me->status, me->data1, me->data2);
        return true;
    }

    return QWidget::event(e);
}

QUrl MainWindow::buildUrl(const QString &action,
                          const QVector<QPair<QString, QString>> &extra)
{
    QUrl url(m_serverEdit->text().trimmed());

    QUrlQuery query;
    query.addQueryItem("action", action);

    for (const auto &p : extra) {
        query.addQueryItem(p.first, p.second);
    }

    url.setQuery(query);
    return url;
}

QJsonObject MainWindow::parseJsonReply(QNetworkReply *reply)
{
    QByteArray bytes = reply->readAll();

    QJsonParseError err;
    QJsonDocument doc = QJsonDocument::fromJson(bytes, &err);

    if (reply->error() != QNetworkReply::NoError) {
        QString msg = reply->errorString();

        if (doc.isObject() && doc.object().contains("error")) {
            msg = doc.object()["error"].toString();
        }

        return QJsonObject{{"__error", msg}};
    }

    if (doc.isObject()) {
        return doc.object();
    }

    return QJsonObject{{"__error", QString("Invalid JSON: %1").arg(err.errorString())}};
}

void MainWindow::log(const QString &msg)
{
    m_log->appendPlainText(QDateTime::currentDateTime().toString("hh:mm:ss") + " " + msg);
}

void MainWindow::addEvent(const QString &msg)
{
    m_eventList->insertItem(0, QDateTime::currentDateTime().toString("hh:mm:ss") + " " + msg);

    while (m_eventList->count() > 500) {
        delete m_eventList->takeItem(m_eventList->count() - 1);
    }
}

void MainWindow::doLogin()
{
    QJsonObject body;
    body["username"] = m_userEdit->text().trimmed();
    body["password"] = m_passEdit->text();

    QNetworkRequest req(buildUrl("login"));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

    QNetworkReply *reply = m_net->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));

    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();

        QJsonObject obj = parseJsonReply(reply);

        if (obj.contains("__error")) {
            log("Login error: " + obj["__error"].toString());
            return;
        }

        m_token = obj["token"].toString();
        m_userId = obj["user_id"].toInt();

        log("Logged in as " + obj["username"].toString());
        m_deviceBtn->setEnabled(true);
    });
}

void MainWindow::doConnectDevice()
{
    if (m_token.isEmpty()) {
        log("Login first.");
        return;
    }

    QJsonObject body;
    body["token"] = m_token;
    body["device_name"] = m_deviceEdit->text().trimmed();

    QNetworkRequest req(buildUrl("device"));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

    QNetworkReply *reply = m_net->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));

    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();

        QJsonObject obj = parseJsonReply(reply);

        if (obj.contains("__error")) {
            log("Device error: " + obj["__error"].toString());
            return;
        }

        int deviceId = obj["device_id"].toInt();
        if (deviceId <= 0) {
            log("Bad device id");
            return;
        }

        stopPolling();

        m_deviceId = deviceId;
        m_lastEventId = obj["last_event_id"].toVariant().toLongLong();

        m_deviceStatus->setText(
            QString("Device ID %1 (%2)")
                .arg(m_deviceId)
                .arg(obj["name"].toString())
        );

        log("Connected device id " + QString::number(m_deviceId));
        startPolling();
    });
}

void MainWindow::startPolling()
{
    if (m_token.isEmpty() || m_deviceId <= 0) {
        return;
    }

    ++m_pollGeneration;
    schedulePoll(m_pollGeneration);
}

void MainWindow::stopPolling()
{
    ++m_pollGeneration;

    if (m_pollReply) {
        m_pollReply->disconnect(this);
        m_pollReply->abort();
        m_pollReply->deleteLater();
        m_pollReply = nullptr;
    }
}

void MainWindow::schedulePoll(int generation)
{
    if (generation != m_pollGeneration || m_pollReply || m_token.isEmpty() || m_deviceId <= 0) {
        return;
    }

    QVector<QPair<QString, QString>> query;
    query.append({"token", m_token});
    query.append({"after", QString::number(m_lastEventId)});
    query.append({"exclude_device", QString::number(m_deviceId)});
    query.append({"timeout", "20"});

    QNetworkRequest req(buildUrl("events", query));
    m_pollReply = m_net->get(req);

    QNetworkReply *reply = m_pollReply;

    // Safety abort if the server does not return from long poll.
    QTimer::singleShot(30000, reply, [reply] {
        reply->abort();
    });

    connect(reply, &QNetworkReply::finished, this, [this, generation, reply] {
        if (m_pollReply == reply) {
            m_pollReply = nullptr;
        }

        QByteArray data = reply->readAll();
        QNetworkReply::NetworkError err = reply->error();
        QString errString = reply->errorString();

        reply->deleteLater();

        if (generation != m_pollGeneration) {
            return;
        }

        if (err == QNetworkReply::NoError) {
            QJsonDocument doc = QJsonDocument::fromJson(data);

            if (doc.isArray()) {
                processEvents(doc.array());
            }

            QTimer::singleShot(0, this, [this, generation] {
                if (generation == m_pollGeneration) {
                    schedulePoll(generation);
                }
            });
        } else {
            log("Poll error: " + errString);

            QTimer::singleShot(1000, this, [this, generation] {
                if (generation == m_pollGeneration) {
                    schedulePoll(generation);
                }
            });
        }
    });
}

void MainWindow::processEvents(const QJsonArray &events)
{
    for (const QJsonValue &val : events) {
        QJsonObject e = val.toObject();

        qint64 id = e["id"].toVariant().toLongLong();
        if (id > m_lastEventId) {
            m_lastEventId = id;
        }

        QString type = e["type"].toString();
        QString deviceName = e["device_name"].toString();

        if (type == "midi") {
            int status = e["status"].toInt();
            int data1 = e["data1"].toInt();
            int data2 = e["data2"].toInt();

            addEvent(QString("MIDI from %1: 0x%2 %3 %4")
                         .arg(deviceName)
                         .arg(status, 2, 16, QLatin1Char('0'))
                         .arg(data1)
                         .arg(data2));

            sendLocalOutput(status, data1, data2);
        } else if (type == "wav") {
            int wavId = e["wav_id"].toInt();
            QString filename = e["filename"].toString();

            addEvent(QString("WAV from %1: %2").arg(deviceName).arg(filename));

            QListWidgetItem *item = new QListWidgetItem(
                QString("%1 (id %2)").arg(filename).arg(wavId)
            );

            item->setData(Qt::UserRole, wavId);
            m_wavList->insertItem(0, item);
        }
    }
}

void MainWindow::sendMidiToServer(int status, int data1, int data2)
{
    if (m_token.isEmpty() || m_deviceId <= 0) {
        return;
    }

    QJsonObject body;
    body["token"] = m_token;
    body["device_id"] = m_deviceId;
    body["status"] = status;
    body["data1"] = data1;
    body["data2"] = data2;

    QNetworkRequest req(buildUrl("midi"));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

    QNetworkReply *reply = m_net->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));

    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();

        if (reply->error() != QNetworkReply::NoError) {
            log("MIDI send error: " + reply->errorString());
        }
    });
}

void MainWindow::sendTestNote(bool noteOn)
{
    if (m_deviceId <= 0) {
        log("Connect device first.");
        return;
    }

    int channel = m_channelSpin->value() - 1;
    int status = (noteOn ? 0x90 : 0x80) | channel;
    int note = m_noteSpin->value();
    int vel = noteOn ? m_velSpin->value() : 0;

    sendMidiToServer(status, note, vel);

    addEvent(QString("Sent test %1: 0x%2 %3 %4")
                 .arg(noteOn ? "Note On" : "Note Off")
                 .arg(status, 2, 16, QLatin1Char('0'))
                 .arg(note)
                 .arg(vel));
}

void MainWindow::browseWav()
{
    QString path = QFileDialog::getOpenFileName(
        this,
        "Choose WAV file",
        QString(),
        "WAV files (*.wav)"
    );

    if (!path.isEmpty()) {
        m_wavFileEdit->setText(path);
    }
}

void MainWindow::uploadWav()
{
    QString path = m_wavFileEdit->text().trimmed();

    if (path.isEmpty() || !QFile::exists(path)) {
        log("Choose a WAV file first.");
        return;
    }

    if (m_token.isEmpty() || m_deviceId <= 0) {
        log("Connect device first.");
        return;
    }

    QHttpMultiPart *multiPart = new QHttpMultiPart(QHttpMultiPart::FormDataType);

    QHttpPart tokenPart;
    tokenPart.setHeader(QNetworkRequest::ContentDispositionHeader,
                        QVariant(QStringLiteral("form-data; name=\"token\"")));
    tokenPart.setBody(m_token.toUtf8());

    QHttpPart devicePart;
    devicePart.setHeader(QNetworkRequest::ContentDispositionHeader,
                         QVariant(QStringLiteral("form-data; name=\"device_id\"")));
    devicePart.setBody(QString::number(m_deviceId).toUtf8());

    QFile *file = new QFile(path);

    if (!file->open(QIODevice::ReadOnly)) {
        delete file;
        delete multiPart;
        log("Cannot open WAV file.");
        return;
    }

    QHttpPart filePart;
    filePart.setHeader(QNetworkRequest::ContentTypeHeader, QVariant(QStringLiteral("audio/wav")));
    filePart.setHeader(QNetworkRequest::ContentDispositionHeader,
                       QVariant(QStringLiteral("form-data; name=\"file\"; filename=\"%1\"")
                                    .arg(QFileInfo(path).fileName())));

    filePart.setBodyDevice(file);
    file->setParent(multiPart);

    multiPart->append(tokenPart);
    multiPart->append(devicePart);
    multiPart->append(filePart);

    QNetworkRequest req(buildUrl("wav"));

    QNetworkReply *reply = m_net->post(req, multiPart);
    multiPart->setParent(reply);

    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();

        if (reply->error() == QNetworkReply::NoError) {
            log("WAV uploaded.");
        } else {
            log("WAV upload error: " + reply->errorString());
        }
    });
}

void MainWindow::playSelectedWav()
{
    QListWidgetItem *item = m_wavList->currentItem();

    if (!item) {
        log("Select a WAV first.");
        return;
    }

    int wavId = item->data(Qt::UserRole).toInt();

    QVector<QPair<QString, QString>> query;
    query.append({"id", QString::number(wavId)});
    query.append({"token", m_token});

    QUrl url = buildUrl("wav_file", query);

    m_player->stop();
    m_player->setMedia(url);
    m_player->play();

    log("Playing WAV id " + QString::number(wavId));
}

void MainWindow::refreshLocalDevices()
{
    m_inCombo->clear();
    m_outCombo->clear();

#ifdef Q_OS_WIN
    int inCount = (int)midiInGetNumDevs();

    for (int i = 0; i < inCount; ++i) {
        MIDIINCAPSA caps;
        if (midiInGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            m_inCombo->addItem(QString::fromLocal8Bit(caps.szPname), i);
        }
    }

    int outCount = (int)midiOutGetNumDevs();

    for (int i = 0; i < outCount; ++i) {
        MIDIOUTCAPSA caps;
        if (midiOutGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            m_outCombo->addItem(QString::fromLocal8Bit(caps.szPname), i);
        }
    }

    if (inCount == 0) {
        m_inCombo->addItem("No MIDI inputs", -1);
    }

    if (outCount == 0) {
        m_outCombo->addItem("No MIDI outputs", -1);
    }
#else
    m_inCombo->addItem("Local MIDI disabled (Windows-only build)", -1);
    m_outCombo->addItem("Local MIDI disabled (Windows-only build)", -1);
#endif
}

void MainWindow::openLocalInput()
{
#ifdef Q_OS_WIN
    closeLocalInput();

    if (m_inCombo->currentData().toInt() < 0) {
        log("No MIDI input selected.");
        return;
    }

    UINT id = (UINT)m_inCombo->currentData().toUInt();

    MMRESULT r = midiInOpen(
        &m_in,
        id,
        (DWORD_PTR)midiInCallback,
        (DWORD_PTR)this,
        CALLBACK_FUNCTION
    );

    if (r != MMSYSERR_NOERROR) {
        log("midiInOpen failed.");
        return;
    }

    r = midiInStart(m_in);

    if (r != MMSYSERR_NOERROR) {
        midiInClose(m_in);
        m_in = nullptr;
        log("midiInStart failed.");
        return;
    }

    log("Opened local MIDI input: " + m_inCombo->currentText());
#else
    log("Local MIDI input not available in this build.");
#endif
}

void MainWindow::openLocalOutput()
{
#ifdef Q_OS_WIN
    closeLocalOutput();

    if (m_outCombo->currentData().toInt() < 0) {
        log("No MIDI output selected.");
        return;
    }

    UINT id = (UINT)m_outCombo->currentData().toUInt();

    MMRESULT r = midiOutOpen(
        &m_out,
        id,
        0,
        0,
        CALLBACK_NULL
    );

    if (r != MMSYSERR_NOERROR) {
        log("midiOutOpen failed.");
        return;
    }

    log("Opened local MIDI output: " + m_outCombo->currentText());
#else
    log("Local MIDI output not available in this build.");
#endif
}

void MainWindow::closeLocalInput()
{
#ifdef Q_OS_WIN
    if (m_in) {
        midiInStop(m_in);
        midiInClose(m_in);
        m_in = nullptr;
        log("Closed local MIDI input.");
    }
#endif
}

void MainWindow::closeLocalOutput()
{
#ifdef Q_OS_WIN
    if (m_out) {
        midiOutClose(m_out);
        m_out = nullptr;
        log("Closed local MIDI output.");
    }
#endif
}

void MainWindow::sendLocalOutput(int status, int data1, int data2)
{
#ifdef Q_OS_WIN
    if (!m_out) {
        return;
    }

    DWORD msg =
        (DWORD)(status & 0xFF) |
        ((DWORD)(data1 & 0xFF) << 8) |
        ((DWORD)(data2 & 0xFF) << 16);

    midiOutShortMsg(m_out, msg);
#else
    Q_UNUSED(status);
    Q_UNUSED(data1);
    Q_UNUSED(data2);
#endif
}

#ifdef Q_OS_WIN
void CALLBACK MainWindow::midiInCallback(HMIDIIN hMidiIn,
                                         UINT wMsg,
                                         DWORD_PTR dwInstance,
                                         DWORD_PTR dwParam1,
                                         DWORD_PTR dwParam2)
{
    Q_UNUSED(hMidiIn);
    Q_UNUSED(dwParam2);

    if (wMsg != MIM_DATA) {
        return;
    }

    MainWindow *self = reinterpret_cast<MainWindow *>(dwInstance);
    if (!self) {
        return;
    }

    int status = (int)(dwParam1 & 0xFF);
    int data1 = (int)((dwParam1 >> 8) & 0xFF);
    int data2 = (int)((dwParam1 >> 16) & 0xFF);

    // Ignore active sensing / timing clock flood.
    if (status == 0xFE || status == 0xF8) {
        return;
    }

    QCoreApplication::postEvent(self, new MidiInputEvent(status, data1, data2));
}
#endif

int main(int argc, char **argv)
{
    QApplication app(argc, argv);

    MainWindow w;
    w.show();

    return app.exec();
}