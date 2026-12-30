<?php
declare(strict_types=1);

/*
    midi_relay.php

    Single-file PHP + SQLite multi-user MIDI relay website/API.

    Actions:
        GET  ?action=page                  Web UI
        POST ?action=login                 Login/register
        GET  ?action=me                    Current user info
        POST ?action=device                Create/get device
        POST ?action=midi                  Send MIDI event
        GET  ?action=events                Long-poll relay events
        POST ?action=wav                   Upload WAV file
        GET  ?action=wav_file              Download/stream WAV file
        GET  ?action=devices               Recently active devices
*/

error_reporting(E_ALL);
ini_set('display_errors', '0');
ini_set('log_errors', '1');

// php.ini usually governs upload limits; this may help where allowed.
@ini_set('post_max_size', '12M');

define('DB_FILE', __DIR__ . '/midi_relay.sqlite');
define('MAX_WAV_BYTES', 10 * 1024 * 1024);
define('EVENT_RETENTION', 100000);

if (($_SERVER['REQUEST_METHOD'] ?? 'GET') === 'OPTIONS') {
    http_response_code(204);
    header('Access-Control-Allow-Origin: *');
    header('Access-Control-Allow-Methods: GET, POST, OPTIONS');
    header('Access-Control-Allow-Headers: Content-Type');
    exit;
}

function db(): PDO
{
    static $pdo = null;

    if ($pdo === null) {
        $pdo = new PDO('sqlite:' . DB_FILE);
        $pdo->setAttribute(PDO::ATTR_ERRMODE, PDO::ERRMODE_EXCEPTION);
        $pdo->exec('PRAGMA journal_mode=WAL;');
        $pdo->exec('PRAGMA busy_timeout=5000;');

        $pdo->exec("
            CREATE TABLE IF NOT EXISTS users (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                username TEXT NOT NULL UNIQUE,
                password_hash TEXT NOT NULL DEFAULT '',
                token TEXT NOT NULL UNIQUE,
                created_at TEXT NOT NULL DEFAULT (datetime('now'))
            );
        ");

        $pdo->exec("
            CREATE TABLE IF NOT EXISTS devices (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
                name TEXT NOT NULL,
                created_at TEXT NOT NULL DEFAULT (datetime('now')),
                last_seen TEXT NOT NULL DEFAULT (datetime('now')),
                UNIQUE(user_id, name)
            );
        ");

        $pdo->exec("
            CREATE TABLE IF NOT EXISTS wav_files (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                user_id INTEGER NOT NULL REFERENCES users(id),
                device_id INTEGER REFERENCES devices(id),
                filename TEXT NOT NULL,
                mime TEXT NOT NULL DEFAULT 'audio/wav',
                size INTEGER NOT NULL,
                data BLOB NOT NULL,
                created_at TEXT NOT NULL DEFAULT (datetime('now'))
            );
        ");

        $pdo->exec("
            CREATE TABLE IF NOT EXISTS events (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                type TEXT NOT NULL CHECK(type IN ('midi', 'wav')),
                user_id INTEGER NOT NULL REFERENCES users(id),
                device_id INTEGER NOT NULL REFERENCES devices(id),
                payload TEXT NOT NULL,
                created_at TEXT NOT NULL DEFAULT (datetime('now'))
            );
        ");

        $pdo->exec("CREATE INDEX IF NOT EXISTS events_id_idx ON events(id);");
    }

    return $pdo;
}

function json_response($data, int $code = 200): void
{
    http_response_code($code);
    header('Content-Type: application/json; charset=utf-8');
    header('Cache-Control: no-store');
    header('Access-Control-Allow-Origin: *');
    echo json_encode($data, JSON_UNESCAPED_SLASHES);
    exit;
}

function get_json_input(): array
{
    static $input = null;

    if ($input === null) {
        $raw = file_get_contents('php://input');
        $decoded = json_decode($raw ?: 'null', true);
        $input = is_array($decoded) ? $decoded : [];
    }

    return $input;
}

function input_value(string $key, $default = null)
{
    if (isset($_GET[$key])) {
        return $_GET[$key];
    }

    if (isset($_POST[$key])) {
        return $_POST[$key];
    }

    $input = get_json_input();
    if (array_key_exists($key, $input)) {
        return $input[$key];
    }

    return $default;
}

function current_token(): string
{
    return (string)input_value('token', '');
}

function require_user(PDO $pdo): array
{
    $token = current_token();

    if ($token === '') {
        json_response(['error' => 'token required'], 401);
    }

    $st = $pdo->prepare('SELECT id, username, token FROM users WHERE token = ?');
    $st->execute([$token]);
    $user = $st->fetch(PDO::FETCH_ASSOC);

    if (!$user) {
        json_response(['error' => 'invalid token'], 401);
    }

    return $user;
}

function get_owned_device(PDO $pdo, int $userId, int $deviceId): ?array
{
    $st = $pdo->prepare('SELECT id, name FROM devices WHERE id = ? AND user_id = ?');
    $st->execute([$deviceId, $userId]);
    $device = $st->fetch(PDO::FETCH_ASSOC);

    return $device ?: null;
}

function prune_events(PDO $pdo): void
{
    $max = (int)$pdo->query('SELECT COALESCE(MAX(id), 0) FROM events')->fetchColumn();

    if ($max > EVENT_RETENTION) {
        $st = $pdo->prepare('DELETE FROM events WHERE id < ?');
        $st->execute([$max - EVENT_RETENTION]);
    }
}

function action_login(PDO $pdo): void
{
    $username = trim((string)input_value('username', ''));
    $password = (string)input_value('password', '');

    if (!preg_match('/^[A-Za-z0-9._\-]{1,64}$/', $username)) {
        json_response(['error' => 'invalid username'], 400);
    }

    $st = $pdo->prepare('SELECT id, password_hash, token FROM users WHERE username = ?');
    $st->execute([$username]);
    $row = $st->fetch(PDO::FETCH_ASSOC);

    if (!$row) {
        $token = bin2hex(random_bytes(32));
        $hash = $password !== '' ? password_hash($password, PASSWORD_DEFAULT) : '';

        $pdo->prepare('INSERT INTO users(username, password_hash, token) VALUES(?, ?, ?)')
            ->execute([$username, $hash, $token]);

        $userId = (int)$pdo->lastInsertId();
    } else {
        if ($row['password_hash'] !== '') {
            if ($password === '' || !password_verify($password, $row['password_hash'])) {
                json_response(['error' => 'bad password'], 401);
            }
        }

        $token = $row['token'];
        $userId = (int)$row['id'];
    }

    json_response([
        'token' => $token,
        'user_id' => $userId,
        'username' => $username,
    ]);
}

function action_me(PDO $pdo): void
{
    $user = require_user($pdo);

    json_response([
        'user_id' => (int)$user['id'],
        'username' => $user['username'],
    ]);
}

function action_device(PDO $pdo): void
{
    $user = require_user($pdo);

    $name = trim((string)input_value('device_name', ''));
    if ($name === '') {
        $name = 'device-' . substr(bin2hex(random_bytes(4)), 0, 6);
    }

    if (strlen($name) > 100) {
        json_response(['error' => 'device name too long'], 400);
    }

    $pdo->prepare('INSERT OR IGNORE INTO devices(user_id, name) VALUES(?, ?)')
        ->execute([(int)$user['id'], $name]);

    $st = $pdo->prepare('SELECT id FROM devices WHERE user_id = ? AND name = ?');
    $st->execute([(int)$user['id'], $name]);
    $device = $st->fetch(PDO::FETCH_ASSOC);

    if (!$device) {
        json_response(['error' => 'could not create device'], 500);
    }

    $pdo->prepare("UPDATE devices SET last_seen = datetime('now') WHERE id = ?")
        ->execute([(int)$device['id']]);

    $lastEventId = (int)$pdo->query('SELECT COALESCE(MAX(id), 0) FROM events')->fetchColumn();

    json_response([
        'device_id' => (int)$device['id'],
        'name' => $name,
        'last_event_id' => $lastEventId,
    ]);
}

function action_midi(PDO $pdo): void
{
    $user = require_user($pdo);

    $deviceId = (int)input_value('device_id', 0);
    $device = get_owned_device($pdo, (int)$user['id'], $deviceId);

    if (!$device) {
        json_response(['error' => 'device not found'], 404);
    }

    $status = (int)input_value('status', -1);
    $data1 = (int)input_value('data1', 0);
    $data2 = (int)input_value('data2', 0);

    if ($status < 0x80 || $status > 0xFF) {
        json_response(['error' => 'invalid MIDI status'], 400);
    }

    foreach ([$data1, $data2] as $byte) {
        if ($byte < 0 || $byte > 255) {
            json_response(['error' => 'invalid MIDI data byte'], 400);
        }
    }

    $payload = json_encode([
        'status' => $status,
        'data1' => $data1,
        'data2' => $data2,
    ]);

    $pdo->prepare('INSERT INTO events(type, user_id, device_id, payload) VALUES(?, ?, ?, ?)')
        ->execute(['midi', (int)$user['id'], (int)$device['id'], $payload]);

    $pdo->prepare("UPDATE devices SET last_seen = datetime('now') WHERE id = ?")
        ->execute([(int)$device['id']]);

    prune_events($pdo);

    json_response([
        'event_id' => (int)$pdo->lastInsertId(),
    ]);
}

function action_wav(PDO $pdo): void
{
    $user = require_user($pdo);

    $deviceId = (int)input_value('device_id', 0);
    $device = get_owned_device($pdo, (int)$user['id'], $deviceId);

    if (!$device) {
        json_response(['error' => 'device not found'], 404);
    }

    if (empty($_FILES['file'])) {
        json_response(['error' => 'file field required'], 400);
    }

    $file = $_FILES['file'];

    if (($file['error'] ?? UPLOAD_ERR_NO_FILE) !== UPLOAD_ERR_OK) {
        json_response(['error' => 'upload error code ' . $file['error']], 400);
    }

    if (!isset($file['size']) || $file['size'] <= 0) {
        json_response(['error' => 'empty file'], 400);
    }

    if ($file['size'] > MAX_WAV_BYTES) {
        json_response(['error' => 'file too large'], 400);
    }

    $filename = basename((string)$file['name']);

    if (!preg_match('/\.wav$/i', $filename)) {
        json_response(['error' => 'only .wav files are allowed'], 400);
    }

    $data = file_get_contents((string)$file['tmp_name']);

    if ($data === false) {
        json_response(['error' => 'could not read uploaded file'], 500);
    }

    if (strlen($data) < 12 || substr($data, 0, 4) !== 'RIFF' || substr($data, 8, 4) !== 'WAVE') {
        json_response(['error' => 'not a valid WAV file'], 400);
    }

    $st = $pdo->prepare('
        INSERT INTO wav_files(user_id, device_id, filename, mime, size, data)
        VALUES(?, ?, ?, ?, ?, ?)
    ');

    $st->bindValue(1, (int)$user['id'], PDO::PARAM_INT);
    $st->bindValue(2, (int)$device['id'], PDO::PARAM_INT);
    $st->bindValue(3, $filename, PDO::PARAM_STR);
    $st->bindValue(4, 'audio/wav', PDO::PARAM_STR);
    $st->bindValue(5, strlen($data), PDO::PARAM_INT);
    $st->bindValue(6, $data, PDO::PARAM_LOB);
    $st->execute();

    $wavId = (int)$pdo->lastInsertId();

    $payload = json_encode([
        'wav_id' => $wavId,
        'filename' => $filename,
        'size' => strlen($data),
    ]);

    $pdo->prepare('INSERT INTO events(type, user_id, device_id, payload) VALUES(?, ?, ?, ?)')
        ->execute(['wav', (int)$user['id'], (int)$device['id'], $payload]);

    $pdo->prepare("UPDATE devices SET last_seen = datetime('now') WHERE id = ?")
        ->execute([(int)$device['id']]);

    prune_events($pdo);

    json_response([
        'wav_id' => $wavId,
        'filename' => $filename,
        'size' => strlen($data),
    ]);
}

function action_events(PDO $pdo): void
{
    $user = require_user($pdo);

    $after = (int)($_GET['after'] ?? 0);
    $timeout = (int)($_GET['timeout'] ?? 20);
    $limit = (int)($_GET['limit'] ?? 200);
    $excludeDevice = (int)($_GET['exclude_device'] ?? 0);

    $timeout = max(0, min(25, $timeout));
    $limit = max(1, min(500, $limit));

    @set_time_limit($timeout + 10);

    $start = microtime(true);

    while (true) {
        $sql = "
            SELECT
                e.id,
                e.type,
                e.user_id,
                e.device_id,
                e.payload,
                e.created_at,
                u.username,
                d.name AS device_name
            FROM events e
            JOIN users u ON u.id = e.user_id
            JOIN devices d ON d.id = e.device_id
            WHERE e.id > ?
        ";

        $params = [$after];

        if ($excludeDevice > 0) {
            $sql .= ' AND e.device_id <> ?';
            $params[] = $excludeDevice;
        }

        $sql .= ' ORDER BY e.id ASC LIMIT ' . $limit;

        $st = $pdo->prepare($sql);
        $st->execute($params);
        $rows = $st->fetchAll(PDO::FETCH_ASSOC);

        if ($rows) {
            $out = [];

            foreach ($rows as $r) {
                $payload = json_decode((string)$r['payload'], true);
                if (!is_array($payload)) {
                    $payload = [];
                }

                $item = [
                    'id' => (int)$r['id'],
                    'type' => $r['type'],
                    'user_id' => (int)$r['user_id'],
                    'device_id' => (int)$r['device_id'],
                    'username' => $r['username'],
                    'device_name' => $r['device_name'],
                    'created_at' => $r['created_at'],
                ];

                $out[] = array_merge($item, $payload);
            }

            json_response($out);
        }

        if ((microtime(true) - $start) >= $timeout) {
            json_response([]);
        }

        usleep(200000);
    }
}

function action_devices(PDO $pdo): void
{
    require_user($pdo);

    $st = $pdo->query("
        SELECT
            d.id,
            d.name,
            d.last_seen,
            u.username
        FROM devices d
        JOIN users u ON u.id = d.user_id
        WHERE d.last_seen >= datetime('now', '-2 minutes')
        ORDER BY d.last_seen DESC
        LIMIT 200
    ");

    json_response($st->fetchAll(PDO::FETCH_ASSOC));
}

function action_wav_file(PDO $pdo): void
{
    require_user($pdo);

    $id = (int)($_GET['id'] ?? 0);

    if ($id <= 0) {
        json_response(['error' => 'id required'], 400);
    }

    $st = $pdo->prepare('SELECT filename, mime, data FROM wav_files WHERE id = ?');
    $st->execute([$id]);
    $row = $st->fetch(PDO::FETCH_ASSOC);

    if (!$row) {
        json_response(['error' => 'wav not found'], 404);
    }

    $filename = basename((string)$row['filename']);
    $filename = str_replace(['"', '\\', "'", "\n", "\r"], '_', $filename);

    header('Content-Type: ' . ($row['mime'] ?: 'audio/wav'));
    header('Content-Disposition: inline; filename="' . $filename . '"');
    header('Content-Length: ' . strlen($row['data']));
    header('Cache-Control: private, max-age=0');

    echo $row['data'];
    exit;
}

function serve_page(): void
{
    header('Content-Type: text/html; charset=utf-8');
    ?>
<!doctype html>
<html>
<head>
    <meta charset="utf-8">
    <meta name="viewport" content="width=device-width, initial-scale=1">
    <title>MIDI Relay</title>
    <style>
        body {
            font-family: system-ui, sans-serif;
            margin: 16px;
            background: #111;
            color: #ddd;
        }
        a { color: #7cc4ff; }
        button, input, select {
            background: #222;
            color: #eee;
            border: 1px solid #444;
            border-radius: 6px;
            padding: 6px 8px;
        }
        button { cursor: pointer; }
        button:hover { background: #2a2a2a; }
        .panel {
            background: #181818;
            border: 1px solid #333;
            border-radius: 10px;
            padding: 12px;
            margin-bottom: 12px;
        }
        .row {
            display: flex;
            flex-wrap: wrap;
            gap: 8px;
            align-items: center;
            margin: 6px 0;
        }
        ol, ul {
            background: #0f0f0f;
            border: 1px solid #333;
            border-radius: 8px;
            padding: 8px;
            height: 180px;
            overflow: auto;
            margin: 6px 0;
        }
        audio { vertical-align: middle; margin-left: 8px; }
        .small { opacity: 0.75; font-size: 12px; }
    </style>
</head>
<body>
    <h1>PHP Multi-User MIDI Relay</h1>

    <div id="loginPanel" class="panel">
        <h2>Login / Register</h2>
        <div class="row">
            <input id="username" placeholder="username" value="">
            <input id="password" type="password" placeholder="password, optional for demo">
            <button id="loginBtn">Login / Register</button>
        </div>
        <div class="small">
            Demo auth: username creates an account. If an account was created without password, it is open.
            For production, add real auth/HTTPS.
        </div>
    </div>

    <div id="mainPanel" class="panel" style="display:none;">
        <div class="row">
            <strong>User:</strong> <span id="who"></span>
            <button id="logoutBtn">Logout</button>
        </div>

        <div class="row">
            <label>Device name</label>
            <input id="deviceName" style="min-width:220px;">
            <button id="connectBtn">Connect device</button>
            <span id="deviceStatus" class="small">Not connected</span>
        </div>

        <div class="row">
            <button id="midiBtn">Enable Web MIDI</button>
            <label>Input</label>
            <select id="midiIn" style="min-width:220px;"></select>
            <label>Output</label>
            <select id="midiOut" style="min-width:220px;"></select>
        </div>

        <div class="row">
            <label>Channel</label>
            <input id="testChannel" type="number" min="1" max="16" value="1" style="width:60px;">
            <label>Note</label>
            <input id="testNote" type="number" min="0" max="127" value="60" style="width:70px;">
            <label>Velocity</label>
            <input id="testVel" type="number" min="0" max="127" value="100" style="width:70px;">
            <button id="noteOnBtn">Note On</button>
            <button id="noteOffBtn">Note Off</button>
        </div>

        <div class="row">
            <input id="wavFile" type="file" accept=".wav,audio/wav">
            <button id="uploadBtn">Upload WAV</button>
            <span id="uploadProgress" class="small"></span>
        </div>

        <div class="row">
            <button id="refreshDevices">Refresh active devices</button>
        </div>
        <ul id="deviceList"></ul>

        <div class="row">
            <strong>Events</strong>
            <button id="clearEvents">Clear</button>
        </div>
        <ol id="events"></ol>

        <strong>Received WAVs</strong>
        <ul id="wavList"></ul>
    </div>

<script>
const API = window.location.href.split('#')[0].split('?')[0];

let token = localStorage.getItem('midi_relay_token') || '';
let username = localStorage.getItem('midi_relay_user') || '';
let userId = 0;
let deviceId = 0;
let lastEventId = 0;
let pollGen = 0;

let midiAccess = null;
let currentInput = null;
let currentOutput = null;

function $(id) {
    return document.getElementById(id);
}

function sleep(ms) {
    return new Promise(r => setTimeout(r, ms));
}

function hex(n) {
    return '0x' + Number(n).toString(16).padStart(2, '0');
}

function addEvent(text) {
    const li = document.createElement('li');
    li.textContent = new Date().toLocaleTimeString() + ' ' + text;
    const ol = $('events');
    ol.insertBefore(li, ol.firstChild);

    while (ol.children.length > 300) {
        ol.removeChild(ol.lastChild);
    }
}

function log(text) {
    addEvent(text);
}

async function api(action, method = 'GET', data = null, form = null) {
    let url = API + '?action=' + encodeURIComponent(action);

    if (method === 'GET' && data) {
        const p = new URLSearchParams();
        for (const [k, v] of Object.entries(data)) {
            if (v !== undefined && v !== null) {
                p.set(k, v);
            }
        }
        url += '&' + p.toString();
    }

    const opts = { method, headers: {} };

    if (form) {
        opts.body = form;
    } else if (data && method !== 'GET') {
        opts.headers['Content-Type'] = 'application/json';
        opts.body = JSON.stringify(data);
    }

    const res = await fetch(url, opts);
    const ct = res.headers.get('content-type') || '';

    if (!res.ok) {
        let msg = 'HTTP ' + res.status;

        try {
            if (ct.includes('application/json')) {
                const j = await res.json();
                if (j && j.error) {
                    msg = j.error;
                }
            } else {
                msg = await res.text();
            }
        } catch (e) {}

        throw new Error(msg);
    }

    if (ct.includes('application/json')) {
        return res.json();
    }

    return res.text();
}

function showMain() {
    $('loginPanel').style.display = 'none';
    $('mainPanel').style.display = 'block';
    $('who').textContent = username;

    if (!$('deviceName').value) {
        $('deviceName').value = 'web-' + Math.floor(1000 + Math.random() * 9000);
    }

    refreshDevices();
}

$('loginBtn').onclick = async () => {
    try {
        const r = await api('login', 'POST', {
            username: $('username').value.trim(),
            password: $('password').value
        });

        token = r.token;
        userId = r.user_id;
        username = r.username;

        localStorage.setItem('midi_relay_token', token);
        localStorage.setItem('midi_relay_user', username);

        showMain();
        log('Logged in as ' + username);
    } catch (e) {
        alert('Login error: ' + e.message);
    }
};

$('logoutBtn').onclick = () => {
    stopPolling();
    token = '';
    deviceId = 0;
    localStorage.removeItem('midi_relay_token');
    localStorage.removeItem('midi_relay_user');
    location.reload();
};

$('connectBtn').onclick = async () => {
    try {
        const r = await api('device', 'POST', {
            token: token,
            device_name: $('deviceName').value.trim()
        });

        deviceId = Number(r.device_id);
        lastEventId = Number(r.last_event_id || 0);

        $('deviceStatus').textContent = 'Device ID ' + deviceId + ' (' + r.name + ')';

        startPolling();
        refreshDevices();
        log('Connected device: ' + r.name);
    } catch (e) {
        alert('Device connect error: ' + e.message);
    }
};

$('midiBtn').onclick = async () => {
    if (!navigator.requestMIDIAccess) {
        log('Web MIDI is not supported in this browser/context. Use localhost or HTTPS.');
        return;
    }

    try {
        midiAccess = await navigator.requestMIDIAccess({ sysex: false });
        refreshMidi();
        midiAccess.onstatechange = refreshMidi;
        log('Web MIDI enabled');
    } catch (e) {
        log('Web MIDI error: ' + e);
    }
};

function refreshMidi() {
    if (!midiAccess) {
        return;
    }

    const prevIn = $('midiIn').value;
    const prevOut = $('midiOut').value;

    $('midiIn').innerHTML = '';
    $('midiOut').innerHTML = '';

    for (const input of midiAccess.inputs.values()) {
        const opt = document.createElement('option');
        opt.value = input.id;
        opt.textContent = input.name;
        $('midiIn').appendChild(opt);
    }

    for (const output of midiAccess.outputs.values()) {
        const opt = document.createElement('option');
        opt.value = output.id;
        opt.textContent = output.name;
        $('midiOut').appendChild(opt);
    }

    if (prevIn && midiAccess.inputs.has(prevIn)) {
        $('midiIn').value = prevIn;
    } else if ($('midiIn').options.length) {
        $('midiIn').selectedIndex = 0;
    }

    if (prevOut && midiAccess.outputs.has(prevOut)) {
        $('midiOut').value = prevOut;
    } else if ($('midiOut').options.length) {
        $('midiOut').selectedIndex = 0;
    }

    setCurrentInput();
    setCurrentOutput();
}

function setCurrentInput() {
    if (!midiAccess) return;

    if (currentInput) {
        currentInput.onmidimessage = null;
    }

    currentInput = midiAccess.inputs.get($('midiIn').value);

    if (currentInput) {
        currentInput.onmidimessage = onMidiMessage;
    }
}

function setCurrentOutput() {
    if (!midiAccess) return;
    currentOutput = midiAccess.outputs.get($('midiOut').value);
}

$('midiIn').onchange = () => setCurrentInput();
$('midiOut').onchange = () => setCurrentOutput();

function onMidiMessage(ev) {
    if (!deviceId || !token) {
        return;
    }

    const bytes = ev.data;
    if (!bytes || bytes.length === 0) {
        return;
    }

    const status = bytes[0];
    if (status < 0x80) {
        return;
    }

    // Ignore active sensing / timing clock flood.
    if (status === 0xFE || status === 0xF8) {
        return;
    }

    const data1 = bytes.length > 1 ? bytes[1] : 0;
    const data2 = bytes.length > 2 ? bytes[2] : 0;

    addEvent(`Local Web MIDI -> ${hex(status)} ${data1} ${data2}`);

    api('midi', 'POST', {
        token: token,
        device_id: deviceId,
        status: status,
        data1: data1,
        data2: data2
    }).catch(e => log('MIDI send error: ' + e.message));
}

function midiBytesForOutput(status, d1, d2) {
    status = Number(status);
    d1 = Number(d1 || 0);
    d2 = Number(d2 || 0);

    if (status >= 0xF8) {
        return [status];
    }

    if (status === 0xF1 || status === 0xF3) {
        return [status, d1];
    }

    if (status === 0xF2) {
        return [status, d1, d2];
    }

    if (status >= 0xF0) {
        return [status];
    }

    const high = status & 0xF0;
    if (high === 0xC0 || high === 0xD0) {
        return [status, d1];
    }

    return [status, d1, d2];
}

function sendTestNote(on) {
    if (!deviceId) {
        alert('Connect a device first.');
        return;
    }

    const ch = parseInt($('testChannel').value, 10) - 1;
    const note = parseInt($('testNote').value, 10);
    const vel = on ? parseInt($('testVel').value, 10) : 0;
    const status = (on ? 0x90 : 0x80) | ch;

    api('midi', 'POST', {
        token: token,
        device_id: deviceId,
        status: status,
        data1: note,
        data2: vel
    })
    .then(() => addEvent(`Sent test ${on ? 'Note On' : 'Note Off'}: ${hex(status)} ${note} ${vel}`))
    .catch(e => log('MIDI send error: ' + e.message));
}

$('noteOnBtn').onclick = () => sendTestNote(true);
$('noteOffBtn').onclick = () => sendTestNote(false);

$('uploadBtn').onclick = () => {
    if (!deviceId) {
        alert('Connect a device first.');
        return;
    }

    const f = $('wavFile').files[0];
    if (!f) {
        alert('Choose a WAV file first.');
        return;
    }

    const fd = new FormData();
    fd.append('token', token);
    fd.append('device_id', deviceId);
    fd.append('file', f);

    const xhr = new XMLHttpRequest();
    xhr.open('POST', API + '?action=wav');

    xhr.onload = () => {
        if (xhr.status >= 200 && xhr.status < 300) {
            log('WAV uploaded: ' + f.name);
            $('wavFile').value = '';
            $('uploadProgress').textContent = '';
        } else {
            let msg = xhr.responseText;
            try {
                msg = JSON.parse(msg).error || msg;
            } catch (e) {}
            alert('Upload error: ' + msg);
        }
    };

    xhr.onerror = () => alert('Upload network error');

    xhr.upload.onprogress = e => {
        if (e.lengthComputable) {
            $('uploadProgress').textContent = Math.round((e.loaded / e.total) * 100) + '%';
        }
    };

    xhr.send(fd);
};

async function refreshDevices() {
    if (!token) return;

    try {
        const devices = await api('devices', 'GET', { token: token });
        const ul = $('deviceList');
        ul.innerHTML = '';

        devices.forEach(d => {
            const li = document.createElement('li');
            li.textContent = `${d.username} / ${d.name} (last seen ${d.last_seen})`;
            ul.appendChild(li);
        });
    } catch (e) {
        log('Devices error: ' + e.message);
    }
}

$('refreshDevices').onclick = refreshDevices;

$('clearEvents').onclick = () => {
    $('events').innerHTML = '';
};

function startPolling() {
    pollGen++;
    pollLoop(pollGen);
}

function stopPolling() {
    pollGen++;
}

async function pollLoop(gen) {
    while (gen === pollGen && token && deviceId) {
        try {
            const events = await api('events', 'GET', {
                token: token,
                after: lastEventId,
                timeout: 25,
                exclude_device: deviceId
            });

            if (gen !== pollGen) {
                return;
            }

            if (Array.isArray(events) && events.length) {
                for (const e of events) {
                    lastEventId = Math.max(lastEventId, Number(e.id || 0));
                    handleEvent(e);
                }
            }
        } catch (e) {
            if (gen !== pollGen) {
                return;
            }

            log('Poll error: ' + e.message);
            await sleep(1000);
        }
    }
}

function handleEvent(e) {
    if (e.type === 'midi') {
        addEvent(`MIDI from ${e.device_name}: ${hex(e.status)} ${e.data1} ${e.data2}`);

        if (currentOutput) {
            try {
                currentOutput.send(midiBytesForOutput(e.status, e.data1, e.data2));
            } catch (err) {}
        }
    } else if (e.type === 'wav') {
        addEvent(`WAV from ${e.device_name}: ${e.filename}`);
        addWav(e);
    }
}

function addWav(e) {
    const li = document.createElement('li');

    const a = document.createElement('a');
    a.href = API + '?action=wav_file&id=' + encodeURIComponent(e.wav_id) + '&token=' + encodeURIComponent(token);
    a.textContent = e.filename;
    a.target = '_blank';

    const audio = document.createElement('audio');
    audio.controls = true;
    audio.src = a.href;
    audio.preload = 'none';

    li.appendChild(a);
    li.appendChild(document.createTextNode(' '));
    li.appendChild(audio);

    const ul = $('wavList');
    ul.insertBefore(li, ul.firstChild);

    while (ul.children.length > 50) {
        ul.removeChild(ul.lastChild);
    }
}

(async function init() {
    if (!token) {
        return;
    }

    try {
        const me = await api('me', 'GET', { token: token });
        userId = me.user_id;
        username = me.username;
        localStorage.setItem('midi_relay_user', username);
        showMain();
    } catch (e) {
        token = '';
        localStorage.removeItem('midi_relay_token');
        localStorage.removeItem('midi_relay_user');
    }
})();
</script>
</body>
</html>
<?php
}

$pdo = db();
$action = (string)($_GET['action'] ?? '');

switch ($action) {
    case '':
    case 'page':
        serve_page();
        break;

    case 'login':
        action_login($pdo);
        break;

    case 'me':
        action_me($pdo);
        break;

    case 'device':
        action_device($pdo);
        break;

    case 'midi':
        action_midi($pdo);
        break;

    case 'events':
        action_events($pdo);
        break;

    case 'wav':
        if (($_SERVER['REQUEST_METHOD'] ?? 'GET') === 'POST') {
            action_wav($pdo);
        } else {
            json_response(['error' => 'use POST for upload'], 405);
        }
        break;

    case 'wav_file':
        action_wav_file($pdo);
        break;

    case 'devices':
        action_devices($pdo);
        break;

    default:
        json_response(['error' => 'unknown action'], 404);
}