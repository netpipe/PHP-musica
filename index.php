<?php
declare(strict_types=1);

/*
    PHP-musica relay - single-file PHP + SQLite MIDI relay for playing together.

    Rooms (join with a code), low-latency delivery, time-stamped notes, WAV sharing per room.
    Runs on ordinary PHP hosting (PHP 7.4+ with pdo_sqlite). No other server software needed.

    API (all JSON; send the token in the header  "Authorization: Bearer <token>"  or as "token" in a POST body)
        POST ?action=login          {username, password}            -> {token, user_id, username}
        POST ?action=logout                                         -> this token stops working
        GET  ?action=time                                           -> {now}            (server clock, ms)
        POST ?action=room_create    {name}                          -> {room_id, code, name}
        POST ?action=room_join      {code}                          -> {room_id, code, name}
        GET  ?action=rooms                                          -> [{room_id, code, name}]
        POST ?action=room_leave     {room_id}
        POST ?action=device         {room_id, device_name, program} -> {device_id, name, last_event_id, now}
        POST ?action=midi           {device_id, events:[{status,data1,data2,t}]}   (or one event inline)
        GET  ?action=events&room_id=&after=&timeout=&exclude_device=   -> {now, last_id, events:[...]}
        GET  ?action=devices&room_id=                               -> players seen in the last 2 minutes
        POST ?action=wav            multipart: device_id, file
        GET  ?action=wav_file&id=&exp=&sig=                         (signed link, handed out in the events)

    Timing: "t" is the moment the note was played, on the SERVER clock (clients sync with ?action=time).
    Receivers play each note at t + their buffer, so the rhythm arrives exactly as it was played.
*/

// ------------------------------------------------------------------ settings (override in config.php)
$CFG = [
    'data_dir'          => __DIR__ . '/data',   // database + signal files; denied to the web by .htaccess
    'poll_step_us'      => 5000,                // how often a waiting listener checks for new notes (5 ms)
    'longpoll_seconds'  => 20,                  // a waiting request returns empty after this long
    'batch_max'         => 256,                 // notes per POST
    'rate_per_second'   => 400,                 // notes per device per second (a fast player does ~30)
    'event_keep_secs'   => 600,                 // notes older than this are deleted
    'wav_max_bytes'     => 10 * 1024 * 1024,
    'room_wav_max_bytes'=> 200 * 1024 * 1024,   // all WAVs of one room
    'rooms_per_user'    => 20,
    'login_fail_limit'  => 10,                  // failed logins per IP+name per 10 minutes
    'allow_origin'      => '',                  // e.g. 'https://example.com' to allow a web page elsewhere
    'allow_url_token'   => false,               // true = also accept ?token= (old clients); tokens in URLs leak into logs
];
if (is_file(__DIR__ . '/config.php')) {
    $over = include __DIR__ . '/config.php';
    if (is_array($over)) $CFG = array_merge($CFG, $over);
}

error_reporting(E_ALL);
ini_set('display_errors', '0');
ini_set('log_errors', '1');

function cfg(string $k) { global $CFG; return $CFG[$k]; }
function now_ms(): float { return microtime(true) * 1000.0; }

if (($_SERVER['REQUEST_METHOD'] ?? 'GET') === 'OPTIONS') {
    send_cors();
    http_response_code(204);
    exit;
}

function send_cors(): void
{
    $o = (string)cfg('allow_origin');
    if ($o !== '') {
        header('Access-Control-Allow-Origin: ' . $o);
        header('Access-Control-Allow-Methods: GET, POST, OPTIONS');
        header('Access-Control-Allow-Headers: Content-Type, Authorization');
        header('Vary: Origin');
    }
}

// ------------------------------------------------------------------ storage
function data_dir(): string
{
    $d = (string)cfg('data_dir');
    if (!is_dir($d)) {
        @mkdir($d, 0700, true);
    }
    if (!is_file($d . '/.htaccess')) {
        @file_put_contents($d . '/.htaccess', "<IfModule mod_authz_core.c>\n  Require all denied\n</IfModule>\n"
                                            . "<IfModule !mod_authz_core.c>\n  Deny from all\n</IfModule>\n");
    }
    if (!is_file($d . '/index.html')) {
        @file_put_contents($d . '/index.html', '');
    }
    return $d;
}

function db(): PDO
{
    static $pdo = null;
    if ($pdo !== null) return $pdo;

    $file = data_dir() . '/midi_relay.sqlite';
    // the old version kept its database in the web folder, where anyone could download it: move it in
    $old = __DIR__ . '/midi_relay.sqlite';
    if (!is_file($file) && is_file($old)) {
        foreach (['', '-wal', '-shm'] as $sfx) {
            if (is_file($old . $sfx)) @rename($old . $sfx, $file . $sfx);
        }
    }
    $pdo = new PDO('sqlite:' . $file);
    $pdo->setAttribute(PDO::ATTR_ERRMODE, PDO::ERRMODE_EXCEPTION);
    $pdo->exec('PRAGMA journal_mode=WAL;');
    $pdo->exec('PRAGMA synchronous=NORMAL;');
    $pdo->exec('PRAGMA busy_timeout=5000;');
    $pdo->exec('PRAGMA foreign_keys=ON;');

    $pdo->exec("CREATE TABLE IF NOT EXISTS users (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        username TEXT NOT NULL UNIQUE,
        password_hash TEXT NOT NULL DEFAULT '',
        token TEXT NOT NULL DEFAULT '',
        created_at TEXT NOT NULL DEFAULT (datetime('now')))");
    // one row per logged-in app/browser, so the web page and the Qt client can both stay logged in
    $pdo->exec("CREATE TABLE IF NOT EXISTS sessions (
        token_hash TEXT PRIMARY KEY,
        user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
        created_at INTEGER NOT NULL)");
    $pdo->exec("CREATE INDEX IF NOT EXISTS sessions_user ON sessions(user_id, created_at)");

    $pdo->exec("CREATE TABLE IF NOT EXISTS rooms (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        code TEXT NOT NULL UNIQUE,
        name TEXT NOT NULL,
        owner_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
        created_at TEXT NOT NULL DEFAULT (datetime('now')))");
    $pdo->exec("CREATE TABLE IF NOT EXISTS room_members (
        room_id INTEGER NOT NULL REFERENCES rooms(id) ON DELETE CASCADE,
        user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
        joined_at TEXT NOT NULL DEFAULT (datetime('now')),
        PRIMARY KEY(room_id, user_id))");

    $pdo->exec("CREATE TABLE IF NOT EXISTS devices (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
        name TEXT NOT NULL,
        created_at TEXT NOT NULL DEFAULT (datetime('now')),
        last_seen TEXT NOT NULL DEFAULT (datetime('now')),
        UNIQUE(user_id, name))");
    add_column($pdo, 'devices', 'room_id', 'INTEGER NOT NULL DEFAULT 0');
    add_column($pdo, 'devices', 'program', 'INTEGER NOT NULL DEFAULT 0');
    add_column($pdo, 'devices', 'rate_window', 'INTEGER NOT NULL DEFAULT 0');
    add_column($pdo, 'devices', 'rate_count', 'INTEGER NOT NULL DEFAULT 0');

    $pdo->exec("CREATE TABLE IF NOT EXISTS wav_files (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        user_id INTEGER NOT NULL REFERENCES users(id),
        device_id INTEGER REFERENCES devices(id),
        filename TEXT NOT NULL,
        mime TEXT NOT NULL DEFAULT 'audio/wav',
        size INTEGER NOT NULL,
        data BLOB NOT NULL,
        created_at TEXT NOT NULL DEFAULT (datetime('now')))");
    add_column($pdo, 'wav_files', 'room_id', 'INTEGER NOT NULL DEFAULT 0');

    // the old events table had no room: rebuild it (old notes are only seconds-relevant anyway)
    $cols = $pdo->query("PRAGMA table_info(events)")->fetchAll(PDO::FETCH_COLUMN, 1);
    if ($cols && !in_array('room_id', $cols, true)) {
        $pdo->exec("DROP TABLE events");
    }
    $pdo->exec("CREATE TABLE IF NOT EXISTS events (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        room_id INTEGER NOT NULL,
        type TEXT NOT NULL CHECK(type IN ('midi', 'wav')),
        user_id INTEGER NOT NULL,
        device_id INTEGER NOT NULL,
        t REAL NOT NULL,
        recv REAL NOT NULL,
        payload TEXT NOT NULL)");
    $pdo->exec("CREATE INDEX IF NOT EXISTS events_room_id ON events(room_id, id)");
    $pdo->exec("CREATE INDEX IF NOT EXISTS events_recv ON events(recv)");

    $pdo->exec("CREATE TABLE IF NOT EXISTS login_fail (
        k TEXT NOT NULL,
        ts INTEGER NOT NULL)");
    $pdo->exec("CREATE INDEX IF NOT EXISTS login_fail_k ON login_fail(k, ts)");

    return $pdo;
}

function add_column(PDO $pdo, string $table, string $col, string $def): void
{
    $cols = $pdo->query("PRAGMA table_info($table)")->fetchAll(PDO::FETCH_COLUMN, 1);
    if (!in_array($col, $cols, true)) {
        $pdo->exec("ALTER TABLE $table ADD COLUMN $col $def");
    }
}

function server_secret(): string
{
    $f = data_dir() . '/secret.key';
    if (!is_file($f)) {
        @file_put_contents($f, bin2hex(random_bytes(32)), LOCK_EX);
        @chmod($f, 0600);
    }
    $s = (string)@file_get_contents($f);
    if (strlen($s) < 32) {
        throw new RuntimeException('cannot read data/secret.key');
    }
    return $s;
}

// signal file per room: holds the newest event id, so waiting listeners can check it cheaply
function signal_file(int $roomId): string { return data_dir() . '/room_' . $roomId . '.sig'; }
function signal_room(int $roomId, int $lastId): void
{
    $f = signal_file($roomId);
    $tmp = $f . '.' . getmypid() . '.tmp';
    if (@file_put_contents($tmp, (string)$lastId) !== false) {
        if (!@rename($tmp, $f)) { @unlink($tmp); @file_put_contents($f, (string)$lastId); }
    }
}
function room_signal(int $roomId): int
{
    $s = @file_get_contents(signal_file($roomId));
    return $s === false ? -1 : (int)$s;
}

// ------------------------------------------------------------------ request helpers
function json_response($data, int $code = 200): void
{
    http_response_code($code);
    header('Content-Type: application/json; charset=utf-8');
    header('Cache-Control: no-store');
    header('X-Content-Type-Options: nosniff');
    send_cors();
    echo json_encode($data, JSON_UNESCAPED_SLASHES);
    exit;
}
function fail(string $msg, int $code = 400): void { json_response(['error' => $msg], $code); }

function get_json_input(): array
{
    static $input = null;
    if ($input === null) {
        $raw = file_get_contents('php://input', false, null, 0, 1024 * 1024);
        $decoded = json_decode($raw ?: 'null', true);
        $input = is_array($decoded) ? $decoded : [];
    }
    return $input;
}
function post_value(string $key, $default = null)
{
    if (isset($_POST[$key])) return $_POST[$key];
    $in = get_json_input();
    return array_key_exists($key, $in) ? $in[$key] : $default;
}
function any_value(string $key, $default = null)
{
    return isset($_GET[$key]) ? $_GET[$key] : post_value($key, $default);
}
function require_post(): void
{
    if (($_SERVER['REQUEST_METHOD'] ?? 'GET') !== 'POST') fail('use POST', 405);
}

function current_token(): string
{
    $h = (string)($_SERVER['HTTP_AUTHORIZATION'] ?? $_SERVER['REDIRECT_HTTP_AUTHORIZATION'] ?? '');
    if (stripos($h, 'Bearer ') === 0) return trim(substr($h, 7));
    if (!empty($_SERVER['HTTP_X_TOKEN'])) return (string)$_SERVER['HTTP_X_TOKEN'];
    $t = (string)post_value('token', '');
    if ($t !== '') return $t;
    if (cfg('allow_url_token') && isset($_GET['token'])) return (string)$_GET['token'];
    return '';
}

function require_user(PDO $pdo): array
{
    $token = current_token();
    if ($token === '') fail('token required (Authorization: Bearer ...)', 401);
    $st = $pdo->prepare('SELECT u.id, u.username FROM sessions s JOIN users u ON u.id = s.user_id WHERE s.token_hash = ?');
    $st->execute([hash('sha256', $token)]);
    $user = $st->fetch(PDO::FETCH_ASSOC);
    if (!$user) fail('invalid token', 401);
    return $user;
}

function require_member(PDO $pdo, int $userId, int $roomId): array
{
    $st = $pdo->prepare('SELECT r.id, r.code, r.name FROM rooms r JOIN room_members m ON m.room_id = r.id
                         WHERE r.id = ? AND m.user_id = ?');
    $st->execute([$roomId, $userId]);
    $room = $st->fetch(PDO::FETCH_ASSOC);
    if (!$room) fail('not a member of this room', 403);
    return $room;
}

function get_owned_device(PDO $pdo, int $userId, int $deviceId): array
{
    $st = $pdo->prepare('SELECT id, name, room_id, program, rate_window, rate_count FROM devices WHERE id = ? AND user_id = ?');
    $st->execute([$deviceId, $userId]);
    $d = $st->fetch(PDO::FETCH_ASSOC);
    if (!$d) fail('device not found', 404);
    if ((int)$d['room_id'] <= 0) fail('device is not in a room: call ?action=device with room_id', 409);
    require_member($pdo, $userId, (int)$d['room_id']);
    return $d;
}

function client_ip(): string { return (string)($_SERVER['REMOTE_ADDR'] ?? '?'); }

function prune(PDO $pdo): void
{
    if (random_int(1, 50) !== 1) return;
    $pdo->prepare('DELETE FROM events WHERE recv < ?')->execute([now_ms() - 1000.0 * (int)cfg('event_keep_secs')]);
    $pdo->prepare('DELETE FROM login_fail WHERE ts < ?')->execute([time() - 600]);
}

function insert_event(PDO $pdo, int $roomId, string $type, int $userId, int $deviceId, float $t, array $payload): int
{
    $pdo->prepare('INSERT INTO events(room_id, type, user_id, device_id, t, recv, payload) VALUES(?, ?, ?, ?, ?, ?, ?)')
        ->execute([$roomId, $type, $userId, $deviceId, $t, now_ms(), json_encode($payload)]);
    return (int)$pdo->lastInsertId();
}

function wav_link(int $wavId): string
{
    $exp = time() + 3600;
    $sig = hash_hmac('sha256', $wavId . '|' . $exp, server_secret());
    return '?action=wav_file&id=' . $wavId . '&exp=' . $exp . '&sig=' . $sig;
}

// ------------------------------------------------------------------ actions
function action_time(): void
{
    json_response(['now' => now_ms()]);
}

function action_login(PDO $pdo): void
{
    require_post();
    $username = trim((string)post_value('username', ''));
    $password = (string)post_value('password', '');
    if (!preg_match('/^[A-Za-z0-9._\-]{3,32}$/', $username)) fail('username: 3-32 letters, digits, . _ -');
    if (strlen($password) < 6 || strlen($password) > 200) fail('password: at least 6 characters');

    $k = client_ip() . '|' . strtolower($username);
    $st = $pdo->prepare('SELECT COUNT(*) FROM login_fail WHERE k = ? AND ts > ?');
    $st->execute([$k, time() - 600]);
    if ((int)$st->fetchColumn() >= (int)cfg('login_fail_limit')) fail('too many failed logins, wait 10 minutes', 429);

    $st = $pdo->prepare('SELECT id, password_hash FROM users WHERE username = ?');
    $st->execute([$username]);
    $row = $st->fetch(PDO::FETCH_ASSOC);
    $token = bin2hex(random_bytes(32));

    if (!$row) {
        // users.token is unused now (sessions hold the hashes) but may be UNIQUE in an old database
        $pdo->prepare("INSERT INTO users(username, password_hash, token) VALUES(?, ?, ?)")
            ->execute([$username, password_hash($password, PASSWORD_DEFAULT), 'unused-' . bin2hex(random_bytes(16))]);
        $userId = (int)$pdo->lastInsertId();
    } else {
        $userId = (int)$row['id'];
        if ($row['password_hash'] === '') {
            // an account from the old version without a password: the first login sets one
            $pdo->prepare('UPDATE users SET password_hash = ? WHERE id = ?')
                ->execute([password_hash($password, PASSWORD_DEFAULT), $userId]);
        } elseif (!password_verify($password, $row['password_hash'])) {
            $pdo->prepare('INSERT INTO login_fail(k, ts) VALUES(?, ?)')->execute([$k, time()]);
            fail('wrong password', 401);
        }
        // wipe the old plain-text token (the old version kept it readable in the database)
        $pdo->prepare("UPDATE users SET token = ? WHERE id = ? AND token NOT LIKE 'unused-%'")
            ->execute(['unused-' . bin2hex(random_bytes(16)), $userId]);
    }
    // only the hash of the token is stored; keep the newest 20 sessions per user
    $pdo->prepare('INSERT INTO sessions(token_hash, user_id, created_at) VALUES(?, ?, ?)')
        ->execute([hash('sha256', $token), $userId, time()]);
    $pdo->prepare('DELETE FROM sessions WHERE user_id = ? AND token_hash NOT IN
                   (SELECT token_hash FROM sessions WHERE user_id = ? ORDER BY created_at DESC, rowid DESC LIMIT 20)')
        ->execute([$userId, $userId]);
    json_response(['token' => $token, 'user_id' => $userId, 'username' => $username]);
}

function action_logout(PDO $pdo): void
{
    require_post();
    require_user($pdo);
    $pdo->prepare('DELETE FROM sessions WHERE token_hash = ?')->execute([hash('sha256', current_token())]);
    json_response(['ok' => true]);
}

function action_me(PDO $pdo): void
{
    $user = require_user($pdo);
    json_response(['user_id' => (int)$user['id'], 'username' => $user['username'], 'now' => now_ms()]);
}

function new_room_code(PDO $pdo): string
{
    $abc = 'ABCDEFGHJKMNPQRSTUVWXYZ23456789';   // no 0/O, 1/I/L
    for ($try = 0; $try < 20; $try++) {
        $c = '';
        for ($i = 0; $i < 8; $i++) $c .= $abc[random_int(0, strlen($abc) - 1)];
        $st = $pdo->prepare('SELECT 1 FROM rooms WHERE code = ?');
        $st->execute([$c]);
        if (!$st->fetchColumn()) return $c;
    }
    throw new RuntimeException('could not make a room code');
}

function action_room_create(PDO $pdo): void
{
    require_post();
    $user = require_user($pdo);
    $name = trim((string)post_value('name', ''));
    if ($name === '') $name = $user['username'] . "'s room";
    if (mb_strlen($name) > 60) fail('room name too long (max 60)');
    $st = $pdo->prepare('SELECT COUNT(*) FROM rooms WHERE owner_id = ?');
    $st->execute([(int)$user['id']]);
    if ((int)$st->fetchColumn() >= (int)cfg('rooms_per_user')) fail('room limit reached', 429);
    $code = new_room_code($pdo);
    $pdo->prepare('INSERT INTO rooms(code, name, owner_id) VALUES(?, ?, ?)')->execute([$code, $name, (int)$user['id']]);
    $roomId = (int)$pdo->lastInsertId();
    $pdo->prepare('INSERT INTO room_members(room_id, user_id) VALUES(?, ?)')->execute([$roomId, (int)$user['id']]);
    json_response(['room_id' => $roomId, 'code' => $code, 'name' => $name]);
}

function action_room_join(PDO $pdo): void
{
    require_post();
    $user = require_user($pdo);
    $code = strtoupper(preg_replace('/[^A-Za-z0-9]/', '', (string)post_value('code', '')));
    $k = client_ip() . '|room';
    $st = $pdo->prepare('SELECT COUNT(*) FROM login_fail WHERE k = ? AND ts > ?');
    $st->execute([$k, time() - 600]);
    if ((int)$st->fetchColumn() >= 30) fail('too many wrong room codes, wait 10 minutes', 429);
    $st = $pdo->prepare('SELECT id, code, name FROM rooms WHERE code = ?');
    $st->execute([$code]);
    $room = $st->fetch(PDO::FETCH_ASSOC);
    if (!$room) {
        $pdo->prepare('INSERT INTO login_fail(k, ts) VALUES(?, ?)')->execute([$k, time()]);
        fail('no room with this code', 404);
    }
    $pdo->prepare('INSERT OR IGNORE INTO room_members(room_id, user_id) VALUES(?, ?)')->execute([(int)$room['id'], (int)$user['id']]);
    json_response(['room_id' => (int)$room['id'], 'code' => $room['code'], 'name' => $room['name']]);
}

function action_rooms(PDO $pdo): void
{
    $user = require_user($pdo);
    $st = $pdo->prepare('SELECT r.id AS room_id, r.code, r.name, (r.owner_id = ?) AS owner FROM rooms r
                         JOIN room_members m ON m.room_id = r.id WHERE m.user_id = ? ORDER BY m.joined_at DESC');
    $st->execute([(int)$user['id'], (int)$user['id']]);
    $rows = $st->fetchAll(PDO::FETCH_ASSOC);
    foreach ($rows as &$r) { $r['room_id'] = (int)$r['room_id']; $r['owner'] = (bool)$r['owner']; }
    json_response($rows);
}

function action_room_leave(PDO $pdo): void
{
    require_post();
    $user = require_user($pdo);
    $pdo->prepare('DELETE FROM room_members WHERE room_id = ? AND user_id = ?')->execute([(int)post_value('room_id', 0), (int)$user['id']]);
    json_response(['ok' => true]);
}

function action_device(PDO $pdo): void
{
    require_post();
    $user = require_user($pdo);
    $roomId = (int)post_value('room_id', 0);
    require_member($pdo, (int)$user['id'], $roomId);
    $name = trim((string)post_value('device_name', ''));
    if ($name === '') $name = 'device-' . bin2hex(random_bytes(3));
    if (mb_strlen($name) > 60) fail('device name too long (max 60)');
    $program = max(0, min(127, (int)post_value('program', 0)));

    $pdo->prepare('INSERT OR IGNORE INTO devices(user_id, name) VALUES(?, ?)')->execute([(int)$user['id'], $name]);
    $pdo->prepare("UPDATE devices SET room_id = ?, program = ?, last_seen = datetime('now') WHERE user_id = ? AND name = ?")
        ->execute([$roomId, $program, (int)$user['id'], $name]);
    $st = $pdo->prepare('SELECT id FROM devices WHERE user_id = ? AND name = ?');
    $st->execute([(int)$user['id'], $name]);
    $deviceId = (int)$st->fetchColumn();

    $st = $pdo->prepare('SELECT COALESCE(MAX(id), 0) FROM events WHERE room_id = ?');
    $st->execute([$roomId]);
    json_response(['device_id' => $deviceId, 'name' => $name, 'room_id' => $roomId, 'program' => $program,
                   'last_event_id' => (int)$st->fetchColumn(), 'now' => now_ms()]);
}

// a MIDI channel message: status 0x80-0xEF, data bytes 0-127
function clean_midi(array $e, float $now): ?array
{
    $s = (int)($e['status'] ?? -1);
    $d1 = (int)($e['data1'] ?? 0);
    $d2 = (int)($e['data2'] ?? 0);
    if ($s < 0x80 || $s > 0xEF) return null;
    if ($d1 < 0 || $d1 > 127 || $d2 < 0 || $d2 > 127) return null;
    $hi = $s & 0xF0;
    if ($hi === 0xC0 || $hi === 0xD0) $d2 = 0;         // 2-byte messages
    $t = isset($e['t']) ? (float)$e['t'] : $now;
    if (!is_finite($t) || abs($t - $now) > 5000.0) $t = $now;   // clock not synced: use arrival time
    return ['status' => $s, 'data1' => $d1, 'data2' => $d2, 't' => $t];
}

function action_midi(PDO $pdo): void
{
    require_post();
    $user = require_user($pdo);
    $dev = get_owned_device($pdo, (int)$user['id'], (int)any_value('device_id', 0));
    $now = now_ms();

    // compact form in the URL, used by the Qt app with an EMPTY body:  &t0=<ms>&ev=status:data1:data2:dt,...
    // (Qt's network code writes headers and body separately and never disables Nagle, so a POST with a body waited
    //  ~40 ms for the server's delayed ACK on every send; headers-only requests go out in one piece)
    $list = post_value('events', null);
    if (!is_array($list) && isset($_GET['ev'])) {
        $t0 = (float)($_GET['t0'] ?? 0);
        $list = [];
        foreach (explode(',', (string)$_GET['ev']) as $item) {
            $p = explode(':', $item);
            if (count($p) !== 4) fail('bad ev item');
            $list[] = ['status' => (int)$p[0], 'data1' => (int)$p[1], 'data2' => (int)$p[2], 't' => $t0 + (float)$p[3]];
        }
    }
    if (!is_array($list)) $list = [['status' => post_value('status', -1), 'data1' => post_value('data1', 0),
                                    'data2' => post_value('data2', 0), 't' => post_value('t', null)]];
    if (count($list) < 1) fail('no events');
    if (count($list) > (int)cfg('batch_max')) fail('too many events in one request (max ' . (int)cfg('batch_max') . ')');

    $clean = [];
    foreach ($list as $e) {
        $c = is_array($e) ? clean_midi($e, $now) : null;
        if ($c === null) fail('invalid MIDI event (status 0x80-0xEF, data 0-127)');
        $clean[] = $c;
    }

    // rate limit per device (per second window)
    $sec = (int)floor($now / 1000);
    $count = ((int)$dev['rate_window'] === $sec ? (int)$dev['rate_count'] : 0) + count($clean);
    if ($count > (int)cfg('rate_per_second')) fail('too many notes per second', 429);

    $roomId = (int)$dev['room_id'];
    $pdo->beginTransaction();
    $pdo->prepare("UPDATE devices SET rate_window = ?, rate_count = ?, last_seen = datetime('now') WHERE id = ?")
        ->execute([$sec, $count, (int)$dev['id']]);
    $last = 0;
    foreach ($clean as $c) {
        $t = $c['t']; unset($c['t']);
        $last = insert_event($pdo, $roomId, 'midi', (int)$user['id'], (int)$dev['id'], $t, $c);
    }
    $pdo->commit();
    signal_room($roomId, $last);
    prune($pdo);
    json_response(['event_id' => $last, 'count' => count($clean), 'now' => $now]);
}

function action_wav(PDO $pdo): void
{
    require_post();
    $user = require_user($pdo);
    $dev = get_owned_device($pdo, (int)$user['id'], (int)post_value('device_id', 0));
    $roomId = (int)$dev['room_id'];

    if (empty($_FILES['file'])) fail('file field required');
    $file = $_FILES['file'];
    if (($file['error'] ?? UPLOAD_ERR_NO_FILE) !== UPLOAD_ERR_OK) fail('upload error code ' . (int)$file['error']);
    $size = (int)($file['size'] ?? 0);
    if ($size <= 0) fail('empty file');
    if ($size > (int)cfg('wav_max_bytes')) fail('file too large (max ' . (int)(cfg('wav_max_bytes') / 1048576) . ' MB)', 413);

    $st = $pdo->prepare('SELECT COALESCE(SUM(size), 0) FROM wav_files WHERE room_id = ?');
    $st->execute([$roomId]);
    if ((int)$st->fetchColumn() + $size > (int)cfg('room_wav_max_bytes')) fail('room storage full', 413);

    $filename = basename((string)$file['name']);
    if (!preg_match('/\.wav$/i', $filename)) fail('only .wav files are allowed');
    $filename = preg_replace('/[^A-Za-z0-9._ \-]/', '_', $filename);
    $data = file_get_contents((string)$file['tmp_name']);
    if ($data === false) fail('could not read uploaded file', 500);
    if (strlen($data) < 12 || substr($data, 0, 4) !== 'RIFF' || substr($data, 8, 4) !== 'WAVE') fail('not a valid WAV file');

    $st = $pdo->prepare('INSERT INTO wav_files(user_id, device_id, room_id, filename, mime, size, data) VALUES(?, ?, ?, ?, ?, ?, ?)');
    $st->bindValue(1, (int)$user['id'], PDO::PARAM_INT);
    $st->bindValue(2, (int)$dev['id'], PDO::PARAM_INT);
    $st->bindValue(3, $roomId, PDO::PARAM_INT);
    $st->bindValue(4, $filename, PDO::PARAM_STR);
    $st->bindValue(5, 'audio/wav', PDO::PARAM_STR);
    $st->bindValue(6, strlen($data), PDO::PARAM_INT);
    $st->bindValue(7, $data, PDO::PARAM_LOB);
    $st->execute();
    $wavId = (int)$pdo->lastInsertId();

    $last = insert_event($pdo, $roomId, 'wav', (int)$user['id'], (int)$dev['id'], now_ms(),
                         ['wav_id' => $wavId, 'filename' => $filename, 'size' => strlen($data)]);
    signal_room($roomId, $last);
    json_response(['wav_id' => $wavId, 'filename' => $filename, 'size' => strlen($data), 'url' => wav_link($wavId)]);
}

function action_wav_file(PDO $pdo): void
{
    $id = (int)($_GET['id'] ?? 0);
    $exp = (int)($_GET['exp'] ?? 0);
    $sig = (string)($_GET['sig'] ?? '');
    if ($id <= 0) fail('id required');
    if ($sig !== '') {
        if ($exp < time() || !hash_equals(hash_hmac('sha256', $id . '|' . $exp, server_secret()), $sig)) fail('link expired or invalid', 403);
        $st = $pdo->prepare('SELECT filename, mime, data FROM wav_files WHERE id = ?');
        $st->execute([$id]);
    } else {
        $user = require_user($pdo);
        $st = $pdo->prepare('SELECT w.filename, w.mime, w.data FROM wav_files w JOIN room_members m ON m.room_id = w.room_id
                             WHERE w.id = ? AND m.user_id = ?');
        $st->execute([$id, (int)$user['id']]);
    }
    $row = $st->fetch(PDO::FETCH_ASSOC);
    if (!$row) fail('wav not found', 404);
    $filename = preg_replace('/[^A-Za-z0-9._ \-]/', '_', basename((string)$row['filename']));
    header('Content-Type: audio/wav');
    header('Content-Disposition: inline; filename="' . $filename . '"');
    header('Content-Length: ' . strlen($row['data']));
    header('Cache-Control: private, max-age=3600');
    header('X-Content-Type-Options: nosniff');
    echo $row['data'];
    exit;
}

function action_events(PDO $pdo): void
{
    $user = require_user($pdo);
    $roomId = (int)($_GET['room_id'] ?? 0);
    require_member($pdo, (int)$user['id'], $roomId);
    $after = (int)($_GET['after'] ?? 0);
    $timeout = max(0, min((int)cfg('longpoll_seconds'), (int)($_GET['timeout'] ?? cfg('longpoll_seconds'))));
    $limit = max(1, min(1000, (int)($_GET['limit'] ?? 500)));
    $exclude = (int)($_GET['exclude_device'] ?? 0);

    @set_time_limit($timeout + 15);
    ignore_user_abort(false);
    $end = microtime(true) + $timeout;
    $step = max(1000, (int)cfg('poll_step_us'));

    $sql = 'SELECT e.id, e.type, e.user_id, e.device_id, e.t, e.recv, e.payload, u.username, d.name AS device_name, d.program
            FROM events e JOIN users u ON u.id = e.user_id JOIN devices d ON d.id = e.device_id
            WHERE e.room_id = ? AND e.id > ?' . ($exclude > 0 ? ' AND e.device_id <> ?' : '') . ' ORDER BY e.id ASC LIMIT ' . $limit;
    $st = $pdo->prepare($sql);
    $params = $exclude > 0 ? [$roomId, $after, $exclude] : [$roomId, $after];

    $seen = -2;
    for (;;) {
        $sig = room_signal($roomId);
        if ($sig !== $seen) {                          // something may be new: ask the database
            $seen = $sig;
            $st->execute($params);
            $rows = $st->fetchAll(PDO::FETCH_ASSOC);
            $st->closeCursor();
            if ($rows) {
                $out = [];
                $lastId = $after;
                foreach ($rows as $r) {
                    $p = json_decode((string)$r['payload'], true);
                    $item = ['id' => (int)$r['id'], 'type' => $r['type'], 'user_id' => (int)$r['user_id'],
                             'device_id' => (int)$r['device_id'], 'username' => $r['username'],
                             'device_name' => $r['device_name'], 'program' => (int)$r['program'],
                             't' => (float)$r['t'], 'recv' => (float)$r['recv']];
                    if (is_array($p)) $item = array_merge($p, $item);
                    if ($r['type'] === 'wav' && isset($p['wav_id'])) $item['url'] = wav_link((int)$p['wav_id']);
                    $out[] = $item;
                    $lastId = (int)$r['id'];
                }
                json_response(['now' => now_ms(), 'last_id' => $lastId, 'events' => $out]);
            }
            if ($sig < 0) {                              // no signal file yet (empty room): wait slower
                usleep(50000);
            }
        }
        if (microtime(true) >= $end) json_response(['now' => now_ms(), 'last_id' => $after, 'events' => []]);
        usleep($step);
    }
}

function action_devices(PDO $pdo): void
{
    $user = require_user($pdo);
    $roomId = (int)($_GET['room_id'] ?? 0);
    require_member($pdo, (int)$user['id'], $roomId);
    $st = $pdo->prepare("SELECT d.id AS device_id, d.name, d.program, d.last_seen, u.username
                         FROM devices d JOIN users u ON u.id = d.user_id
                         WHERE d.room_id = ? AND d.last_seen >= datetime('now', '-2 minutes')
                         ORDER BY d.last_seen DESC LIMIT 200");
    $st->execute([$roomId]);
    $rows = $st->fetchAll(PDO::FETCH_ASSOC);
    foreach ($rows as &$r) { $r['device_id'] = (int)$r['device_id']; $r['program'] = (int)$r['program']; }
    json_response($rows);
}

function action_ping(PDO $pdo): void           // keeps a quiet player listed as active
{
    require_post();
    $user = require_user($pdo);
    $dev = get_owned_device($pdo, (int)$user['id'], (int)post_value('device_id', 0));
    $pdo->prepare("UPDATE devices SET last_seen = datetime('now') WHERE id = ?")->execute([(int)$dev['id']]);
    json_response(['now' => now_ms()]);
}

// ------------------------------------------------------------------ dispatch
$action = (string)($_GET['action'] ?? '');
try {
    switch ($action) {
        case '': case 'page':  define('MIDI_RELAY', 1); require __DIR__ . '/ui.php'; exit;
        case 'time':           action_time(); break;
        case 'login':          action_login(db()); break;
        case 'logout':         action_logout(db()); break;
        case 'me':             action_me(db()); break;
        case 'room_create':    action_room_create(db()); break;
        case 'room_join':      action_room_join(db()); break;
        case 'rooms':          action_rooms(db()); break;
        case 'room_leave':     action_room_leave(db()); break;
        case 'device':         action_device(db()); break;
        case 'midi':           action_midi(db()); break;
        case 'events':         action_events(db()); break;
        case 'devices':        action_devices(db()); break;
        case 'ping':           action_ping(db()); break;
        case 'wav':            action_wav(db()); break;
        case 'wav_file':       action_wav_file(db()); break;
        default:               fail('unknown action', 404);
    }
} catch (Throwable $e) {
    error_log('midi relay: ' . $e->getMessage() . ' @' . $e->getFile() . ':' . $e->getLine());
    if (db_in_tx()) { try { db()->rollBack(); } catch (Throwable $x) {} }
    json_response(['error' => 'server error'], 500);
}

function db_in_tx(): bool { try { return db()->inTransaction(); } catch (Throwable $e) { return false; } }
