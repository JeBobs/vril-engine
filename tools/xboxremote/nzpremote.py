#!/usr/bin/env python3
"""nzpremote - debug tool for NZ:P Xbox
Usage:
    deploy      upload default.xbe (and optionally the game data) over FTP
    ping        is anything alive on the RemoteControl port?
    status      what is the game doing?
    console     pull the Con_Printf scrollback
    cmd <text>  run a console command (i.e. map, give, noclip, etc)
    shot        grab the live frame as a PNG/BMP
    exit        return to the dashboard
    reboot      cold boot the console
    smoke       deploy -> wait -> screenshot -> dump console, in one go
    xbes        list the launcher's scanned titles (launcher role)
    launch      start a title by index or name (launcher role)
    cycle       launch and report in one step
    bootlog     boot milestones from RAM; answers even when Host_Init fails
    crash       the crash dump from RAM, symbolicated against the .map
Console configuration comes from xbox_deploy.env at the root of the repo.
"""

import argparse
import ftplib
import os
import socket
import struct
import sys
import time

DEFAULT_PORT = 1001
CONNECT_TIMEOUT = 3.0
IO_TIMEOUT = 20.0

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

# ---------------------------------------------------------------------------
# Build layout. Kept in step with tools/xboxbuild/nzpbuild.py, Makefile.xbox and
# nzportable.vcxproj -- see nzpbuild.py for why the target name carries the
# configuration instead of the directory doing it.
# ---------------------------------------------------------------------------
BUILD_DIR = os.path.join(REPO_ROOT, "Build")
GAME_DIR = os.path.join(BUILD_DIR, "Game")
XBOX_DIR = os.path.join(BUILD_DIR, "Xbox")
ISO_DIR = os.path.join(BUILD_DIR, "ISO")
DEFAULT_CONFIG = "Release"


def target_name(config=DEFAULT_CONFIG):
    return "nzportable_Xbox_" + config


def stage_dir(config=DEFAULT_CONFIG):
    return os.path.join(XBOX_DIR, config)


def default_xbe_path(config=DEFAULT_CONFIG):
    """The XBE to deploy: the staged default.xbe, falling back to build/Game."""
    staged = os.path.join(stage_dir(config), "default.xbe")
    if os.path.isfile(staged):
        return staged
    return os.path.join(GAME_DIR, target_name(config) + ".xbe")


def default_map_path(config=DEFAULT_CONFIG):
    """Symbols for the deployed image.

    default.map is preferred over the one in build/Game because it is staged
    beside the XBE that was actually packed and deployed. If a later build has
    overwritten build/Game but the console is still running the old image, the
    staged copy is the one that matches -- and symbolicating against the wrong
    .map produces confident, wrong answers rather than an obvious failure.
    """
    staged = os.path.join(stage_dir(config), "default.map")
    if os.path.isfile(staged):
        return staged
    return os.path.join(GAME_DIR, target_name(config) + ".map")


class RemoteError(Exception):
    pass


def write_text(text):
    """Print console/log text.
    """
    encoding = getattr(sys.stdout, "encoding", None) or "utf-8"
    sys.stdout.write(text.encode(encoding, "replace").decode(encoding, "replace"))


# ---------------------------------------------------------------------------
# Config
# ---------------------------------------------------------------------------
def load_env(path=None):
    """Read xbox_deploy.env. Every '"' is stripped, not just surrounding ones,
    so a path may quote an interior segment and still resolve."""
    env = {
        "FTP_HOST": "",
        "FTP_USER": "xbox",
        "FTP_PASS": "xbox",
        "FTP_PORT": "21",
        "REMOTE_DIR": "/",
        "REMOTE_PORT": str(DEFAULT_PORT),
    }
    path = path or os.path.join(REPO_ROOT, "xbox_deploy.env")
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8-sig", errors="replace") as handle:
            for line in handle:
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                key, value = line.split("=", 1)
                env[key.strip()] = value.strip().replace('"', "")
    return env


# ---------------------------------------------------------------------------
# Transport -- one command per connection, the console closes after replying
# ---------------------------------------------------------------------------
def _connect(host, port):
    sock = socket.create_connection((host, port), timeout=CONNECT_TIMEOUT)
    sock.settimeout(IO_TIMEOUT)
    return sock


def _read_line(sock):
    """Read one CRLF-terminated line byte-at-a-time; a payload may follow."""
    out = bytearray()
    while True:
        b = sock.recv(1)
        if not b:
            raise RemoteError("connection closed while reading the reply")
        if b == b"\n":
            break
        if b != b"\r":
            out += b
    return out.decode("ascii", "replace")


def _read_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(min(65536, n - len(buf)))
        if not chunk:
            raise RemoteError("short read: %d of %d bytes" % (len(buf), n))
        buf += chunk
    return bytes(buf)


def send_command(host, port, command):
    sock = _connect(host, port)
    try:
        sock.sendall(command.encode("ascii") + b"\r\n")
        return _read_line(sock)
    finally:
        sock.close()


def try_command(host, port, command):
    """send_command that treats 'the console is off' as an ordinary answer."""
    try:
        return send_command(host, port, command)
    except (OSError, RemoteError):
        return ""


def fetch_payload(host, port, command, kind):
    """Commands that answer '200 <kind> <n>' followed by n bytes."""
    sock = _connect(host, port)
    try:
        sock.sendall(command.encode("ascii") + b"\r\n")
        header = _read_line(sock)
        parts = header.split()
        if len(parts) != 3 or parts[0] != "200" or parts[1] != kind:
            raise RemoteError("console refused: %s" % header)
        return _read_exact(sock, int(parts[2]))
    finally:
        sock.close()


def wait_for_game(host, port, timeout=120, interval=3, verbose=True):
    """Poll until the game answers PING. Returns True on success.

    A bare LOAD distinguishes roles: 'usage' means the GAME is up, 'not game'
    means we are still sitting in a launcher.
    """
    deadline = time.time() + timeout
    while time.time() < deadline:
        reply = try_command(host, port, "PING")
        if reply.startswith("OK"):
            if verbose:
                print("  console answered: %s" % reply)
            return True
        if verbose:
            print("  waiting for console... (%ds left)" % int(deadline - time.time()))
        time.sleep(interval)
    return False


# ---------------------------------------------------------------------------
# BMP helpers -- the console sends 24bpp bottom-up
# ---------------------------------------------------------------------------
def bmp_to_png(bmp):
    """Convert to PNG with zlib+struct so the result opens anywhere.

    Written by hand rather than via Pillow to keep this stdlib-only.
    """
    import zlib

    if len(bmp) < 54 or bmp[:2] != b"BM":
        raise RemoteError("not a BMP")
    offset = struct.unpack_from("<I", bmp, 10)[0]
    width = struct.unpack_from("<i", bmp, 18)[0]
    height = struct.unpack_from("<i", bmp, 22)[0]
    bpp = struct.unpack_from("<H", bmp, 28)[0]
    if bpp != 24:
        raise RemoteError("expected 24bpp, got %d" % bpp)

    bottom_up = height > 0
    height = abs(height)
    row_bytes = ((width * 3) + 3) & ~3

    raw = bytearray()
    for y in range(height):
        src = (height - 1 - y) if bottom_up else y      # PNG rows run top-down
        base = offset + src * row_bytes
        row = bmp[base:base + width * 3]
        raw.append(0)                                   # PNG filter type: none
        out = bytearray(width * 3)
        for x in range(width):                          # BMP is BGR, PNG is RGB
            b, g, r = row[x * 3], row[x * 3 + 1], row[x * 3 + 2]
            out[x * 3], out[x * 3 + 1], out[x * 3 + 2] = r, g, b
        raw += out

    def chunk(tag, data):
        return (struct.pack(">I", len(data)) + tag + data
                + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", ihdr)
            + chunk(b"IDAT", zlib.compress(bytes(raw), 6))
            + chunk(b"IEND", b""))


# ---------------------------------------------------------------------------
# Deploy
# ---------------------------------------------------------------------------
def deploy(env, xbe_path, data_dir=None, verbose=True):
    host, user = env["FTP_HOST"], env["FTP_USER"]
    password, port = env["FTP_PASS"], int(env.get("FTP_PORT", 21))
    remote_dir = env.get("REMOTE_DIR", "/")

    if not os.path.exists(xbe_path):
        raise RemoteError("no XBE at %s -- build first" % xbe_path)

    ftp = ftplib.FTP()
    ftp.connect(host, port, timeout=15)
    ftp.login(user, password)
    ftp.cwd(remote_dir)

    def put(local, remote):
        size = os.path.getsize(local)
        if verbose:
            print("  %s (%.1f MB)" % (remote, size / 1048576.0))
        with open(local, "rb") as handle:
            ftp.storbinary("STOR %s" % remote, handle, blocksize=32768)

    put(xbe_path, "default.xbe")

    if data_dir:
        for root, _dirs, files in os.walk(data_dir):
            rel = os.path.relpath(root, data_dir).replace("\\", "/")
            if rel != ".":
                try:
                    ftp.mkd(rel)
                except ftplib.error_perm:
                    pass                      # already there
            for name in files:
                low = name.lower()
                # never push a config.cfg: FATX is case-insensitive, so the
                # stale CONFIG.CFG in the data set was overwriting the
                # console's own saved settings on every deploy
                if low == "config.cfg":
                    continue
                # the XBE went up explicitly above; the .map is PC-side
                # symbolication material, not console data
                if rel == "." and low in ("default.xbe", "default.map"):
                    continue
                remote = name if rel == "." else "%s/%s" % (rel, name)
                put(os.path.join(root, name), remote)

    ftp.quit()


# ---------------------------------------------------------------------------
# Commands
# ---------------------------------------------------------------------------
def cmd_ping(env, args):
    reply = try_command(env["FTP_HOST"], args.port, "PING")
    print(reply or "(no answer -- console off, or an old build without RemoteControl)")
    return 0 if reply else 1


def cmd_status(env, args):
    print(try_command(env["FTP_HOST"], args.port, "STATUS") or "(no answer)")
    return 0


def cmd_console(env, args):
    data = fetch_payload(env["FTP_HOST"], args.port, "CONSOLE %d" % args.lines, "CONSOLE")
    write_text(data.decode("ascii", "replace"))
    return 0


def cmd_cmd(env, args):
    print(send_command(env["FTP_HOST"], args.port, "CMD " + " ".join(args.text)))
    return 0


def cmd_shot(env, args):
    bmp = fetch_payload(env["FTP_HOST"], args.port, "SCREENSHOT", "BMP")
    out = args.out or os.path.join(REPO_ROOT, "_captures",
                                   "shot_%s.png" % time.strftime("%Y%m%d_%H%M%S"))
    os.makedirs(os.path.dirname(out), exist_ok=True)
    if out.lower().endswith(".bmp"):
        open(out, "wb").write(bmp)
    else:
        open(out, "wb").write(bmp_to_png(bmp))
    print("wrote %s (%d bytes from console)" % (out, len(bmp)))
    return 0


def cmd_bootlog(env, args):
    """Pull the in-RAM boot milestones over the wire.

    Unlike `logs` this needs no writable path on the console and no engine
    state, so it answers even when Host_Init never finished.
    """
    data = fetch_payload(env["FTP_HOST"], args.port, "BOOTLOG", "BOOTLOG")
    write_text(data.decode("ascii", "replace"))
    if args.out:
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "wb") as handle:
            handle.write(data)
        print("\nsaved %s" % args.out)
    return 0


def fetch_xbes(host, port):
    """XBES -> [(index, selected, label, path)].

    Header is '200 XBES <sent> <total> <bytes>'. Both counts are reported so a
    listing clipped by the console's reply buffer is visible rather than
    silently short -- if sent < total, say so instead of pretending.
    """
    sock = _connect(host, port)
    try:
        sock.sendall(b"XBES\r\n")
        header = _read_line(sock)
        parts = header.split()
        if len(parts) != 5 or parts[0] != "200" or parts[1] != "XBES":
            raise RemoteError(header)
        sent, total, nbytes = int(parts[2]), int(parts[3]), int(parts[4])
        payload = _read_exact(sock, nbytes).decode("ascii", "replace")
    finally:
        sock.close()

    rows = []
    for line in payload.split("\n"):
        if not line.strip():
            continue
        fields = line.split("\t")
        if len(fields) >= 4:
            rows.append((fields[0], fields[1] == "*", fields[2], fields[3]))
    return rows, sent, total


def cmd_xbes(env, args):
    rows, sent, total = fetch_xbes(env["FTP_HOST"], args.port)
    for index, selected, label, path in rows:
        print("%s %-3s %-24s %s" % ("*" if selected else " ", index, label, path))
    if sent < total:
        print("\n(showing %d of %d -- the rest did not fit in the reply)" % (sent, total))
    return 0


def cmd_launch(env, args):
    """LAUNCH [<index|name>]. Bare means the launcher's configured game_xbe.

    A name is matched against label, file name and full path. Note that every
    entry's file name is 'default.xbe', so 'launch default.xbe' is ambiguous by
    construction and the console refuses it rather than booting whichever title
    happened to scan first -- pass the folder label or the index.
    """
    command = "LAUNCH %s" % args.target if args.target else "LAUNCH"
    reply = send_command(env["FTP_HOST"], args.port, command)
    print(reply)
    return 0 if reply.startswith("OK") else 1


def cmd_keylog(env, args):
    """Show the key edges the pad has produced (KEYLOG CLEAR to reset)."""
    if args.clear:
        print(send_command(env["FTP_HOST"], args.port, "KEYLOG CLEAR"))
        return 0
    data = fetch_payload(env["FTP_HOST"], args.port, "KEYLOG", "KEYLOG")
    if not data:
        print("(no key events recorded)")
        return 0
    write_text(data.decode("ascii", "replace"))
    return 0


def cmd_crash(env, args):
    """Pull the crash dump from RAM, symbolicated if a .map is available."""
    sock = _connect(env["FTP_HOST"], args.port)
    try:
        sock.sendall(b"CRASH\r\n")
        header = _read_line(sock)
        if header.startswith("204"):
            print("no crash recorded")
            return 0
        parts = header.split()
        if len(parts) != 3 or parts[0] != "200" or parts[1] != "CRASH":
            raise RemoteError("unexpected reply: %s" % header)
        data = _read_exact(sock, int(parts[2]))
    finally:
        sock.close()

    raw = data.decode("ascii", "replace")
    out = args.out or os.path.join(REPO_ROOT, "_captures",
                                   "crash_%s.log" % time.strftime("%Y%m%d_%H%M%S"))
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w", encoding="ascii", errors="replace") as handle:
        handle.write(raw)

    map_path = args.map or default_map_path()
    if os.path.exists(map_path):
        ns = argparse.Namespace(log=out, map=map_path)
        cmd_symbolicate(env, ns)
    else:
        sys.stdout.write(raw)
    print("\nsaved %s" % out)
    return 0


def cmd_cycle(env, args):
    """launcher -> LAUNCH -> wait -> report, with no hands on the console.

    This is the loop the port was missing: LAUNCH lets the launcher start a
    title over the wire, and the game's fatal paths hand back to the launcher
    when they die, so a failing build no longer needs someone to walk over and
    press a button.
    """
    host, port = env["FTP_HOST"], args.port
    target = args.target

    reply = try_command(host, port, "PING")
    if not reply.startswith("OK LAUNCHER"):
        print("not at the launcher (PING said %r)" % (reply or "nothing"))
        if reply.startswith("OK GAME"):
            print("a game is running; send 'exit' or 'reboot' first")
        return 1

    rows, sent, total = fetch_xbes(host, port)
    match = [r for r in rows if target.lower() in r[2].lower()]
    if not match:
        print("no title matching %r in %d entries:" % (target, total))
        for index, _sel, label, path in rows:
            print("   %-3s %-24s %s" % (index, label, path))
        return 1
    if len(match) > 1:
        print("%r is ambiguous across %d entries:" % (target, len(match)))
        for index, _sel, label, path in match:
            print("   %-3s %-24s %s" % (index, label, path))
        return 1

    print("launching %s (%s)" % (match[0][2], match[0][3]))
    reply = send_command(host, port, "LAUNCH %s" % match[0][0])
    print("  %s" % reply)
    if not reply.startswith("OK"):
        return 1

    deadline = time.time() + args.timeout
    while time.time() < deadline:
        time.sleep(2)
        if try_command(host, port, "PING").startswith("OK GAME"):
            break
    else:
        print("game never answered within %ds" % args.timeout)
        return 1

    print("\n=== boot log ===")
    try:
        sys.stdout.write(fetch_payload(host, port, "BOOTLOG", "BOOTLOG")
                         .decode("ascii", "replace"))
    except (OSError, RemoteError) as exc:
        print("(bootlog unavailable: %s)" % exc)

    print("\n=== status ===")
    print(try_command(host, port, "STATUS") or "(no answer)")
    return 0


def cmd_watch(env, args):
    """Poll until the game answers, then immediately pull the boot log.

    A fatal error holds the channel open for a fixed window before returning to
    the dashboard, so this is the way to catch one: start it, then launch.
    """
    host = env["FTP_HOST"]
    deadline = time.time() + args.timeout
    seen_game = False

    while time.time() < deadline:
        reply = try_command(host, args.port, "PING")
        if reply.startswith("OK GAME"):
            if not seen_game:
                print("game is up -- pulling boot log")
                seen_game = True
            try:
                data = fetch_payload(host, args.port, "BOOTLOG", "BOOTLOG")
                write_text(data.decode("ascii", "replace"))
                return 0
            except (OSError, RemoteError) as exc:
                print("  bootlog not ready (%s), retrying" % exc)
        time.sleep(1)

    print("timed out after %ds without an 'OK GAME'" % args.timeout)
    return 1


def cmd_logs(env, args):
    """Pull nzp_boot.log / nzp_crash.log off the console over FTP.

    This is the path that still works when the game is wedged: the logs are
    written and flushed line-by-line next to the XBE, so power-cycling back to
    the launcher (which serves FTP) leaves them readable.
    """
    ftp = ftplib.FTP()
    ftp.connect(env["FTP_HOST"], int(env.get("FTP_PORT", 21)), timeout=15)
    ftp.login(env["FTP_USER"], env["FTP_PASS"])
    ftp.cwd(env.get("REMOTE_DIR", "/").rstrip("/") + "/" + args.dir.strip("/"))

    out_dir = args.out or os.path.join(REPO_ROOT, "_captures")
    os.makedirs(out_dir, exist_ok=True)

    found = 0
    for name in ("nzp_boot.log", "nzp_crash.log"):
        try:
            chunks = []
            ftp.retrbinary("RETR %s" % name, chunks.append)
            data = b"".join(chunks)
        except ftplib.error_perm:
            print("%-16s (not present)" % name)
            continue

        dest = os.path.join(out_dir, name)
        with open(dest, "wb") as handle:
            handle.write(data)
        found += 1
        print("=== %s (%d bytes) -> %s" % (name, len(data), dest))
        write_text(data.decode("ascii", "replace"))
        print()

    ftp.quit()
    return 0 if found else 1


def load_map(path):
    """Parse an MSVC .map into a sorted [(address, name)] table.

    The interesting column is 'Rva+Base'; the leading 'section:offset' is not
    what the crash log records.
    """
    syms = []
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        started = False
        for line in handle:
            if "Rva+Base" in line:
                started = True
                continue
            if not started:
                continue
            parts = line.split()
            # e.g.  0001:00000000  _main  00011000 f  sys_xbox.obj
            if len(parts) >= 3 and ":" in parts[0]:
                try:
                    addr = int(parts[2], 16)
                except ValueError:
                    continue
                syms.append((addr, parts[1]))
    syms.sort()
    return syms


def cmd_symbolicate(env, args):
    """Resolve the raw addresses in a crash log against the build's .map."""
    import bisect
    import re

    map_path = args.map or default_map_path()
    if not os.path.exists(map_path):
        print("no .map at %s (pass --map)" % map_path, file=sys.stderr)
        return 1

    syms = load_map(map_path)
    if not syms:
        print("no symbols parsed from %s" % map_path, file=sys.stderr)
        return 1
    addrs = [s[0] for s in syms]
    print("# %d symbols from %s\n" % (len(syms), os.path.basename(map_path)))

    def resolve(addr):
        i = bisect.bisect_right(addrs, addr) - 1
        if i < 0:
            return None
        return syms[i][1], addr - syms[i][0]

    with open(args.log, "r", encoding="ascii", errors="replace") as handle:
        for line in handle:
            line = line.rstrip("\n")
            m = re.search(r"\[\d+\]\s+([0-9A-Fa-f]{8})", line)
            if m:
                hit = resolve(int(m.group(1), 16))
                if hit:
                    print("%s   %s +0x%X" % (line, hit[0], hit[1]))
                    continue
            print(line)
    return 0


def cmd_exit(env, args):
    print(try_command(env["FTP_HOST"], args.port, "EXIT") or "(no answer)")
    return 0


def cmd_reboot(env, args):
    print(try_command(env["FTP_HOST"], args.port, "REBOOT") or "(no answer)")
    return 0


# `--data` with no value: sentinel for "the staged tree".
DATA_STAGED = "<staged>"


def resolve_deploy_data(explicit):
    """What to mirror alongside the XBE.

    No --data keeps the fast XBE-only deploy. A bare --data means the staged
    tree -- the one with the ADPCM-transcoded tracks and without the stale
    config.cfg. An explicit path is honoured but warned about if it looks like
    raw game data, since pushing NZP_DATA directly ships music the console
    cannot play.
    """
    if explicit is None:
        return None

    if explicit == DATA_STAGED:
        staged = stage_dir()
        if not os.path.isfile(os.path.join(staged, "default.xbe")):
            raise RemoteError("no staged tree at %s -- run nzpbuild stage first"
                              % staged)
        return staged

    if (glob_any(explicit, "nzp/tracks/**/*.mp3")
            or glob_any(explicit, "nzp/config.cfg")
            or glob_any(explicit, "nzp/CONFIG.CFG")):
        print("warning: %s looks like raw game data (mp3 tracks and/or a "
              "config.cfg); the staged tree under %s is what the console "
              "should get" % (explicit, stage_dir()))
    return explicit


def glob_any(base, pattern):
    import glob as _glob
    return bool(_glob.glob(os.path.join(base, pattern), recursive=True))


def cmd_deploy(env, args):
    data = resolve_deploy_data(args.data)
    print("deploying to %s:%s%s" % (env["FTP_HOST"], env.get("REMOTE_DIR", "/"),
                                    (" (data: %s)" % data) if data else ""))
    deploy(env, args.xbe, data)
    print("done")
    return 0


def cmd_smoke(env, args):
    """The whole loop: deploy, wait for the game, screenshot, dump the console.

    This is the thing to run after a build -- it either produces a picture of
    the game running on real hardware, or the console log explaining why not.
    """
    host = env["FTP_HOST"]

    if not args.no_deploy:
        print("[1/4] deploy")
        deploy(env, args.xbe, resolve_deploy_data(args.data))
        print("      rebooting into the new build")
        try_command(host, args.port, "REBOOT")
        time.sleep(5)
    else:
        print("[1/4] deploy skipped")

    print("[2/4] waiting for the game")
    if not wait_for_game(host, args.port, timeout=args.timeout):
        print("      FAILED: no answer on %s:%d" % (host, args.port))
        return 1

    print("[3/4] status")
    print("      " + (try_command(host, args.port, "STATUS") or "(none)"))

    if args.map:
        print("      loading map %s" % args.map)
        send_command(host, args.port, "CMD map %s" % args.map)
        time.sleep(args.settle)

    print("[4/4] capture")
    stamp = time.strftime("%Y%m%d_%H%M%S")
    out_dir = os.path.join(REPO_ROOT, "_captures")
    os.makedirs(out_dir, exist_ok=True)

    try:
        bmp = fetch_payload(host, args.port, "SCREENSHOT", "BMP")
        png = os.path.join(out_dir, "smoke_%s.png" % stamp)
        open(png, "wb").write(bmp_to_png(bmp))
        print("      screenshot: %s" % png)
    except (OSError, RemoteError) as exc:
        print("      screenshot FAILED: %s" % exc)

    try:
        log = fetch_payload(host, args.port, "CONSOLE 200", "CONSOLE")
        txt = os.path.join(out_dir, "smoke_%s.txt" % stamp)
        open(txt, "wb").write(log)
        print("      console:    %s" % txt)
    except (OSError, RemoteError) as exc:
        print("      console FAILED: %s" % exc)

    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--env", help="path to xbox_deploy.env")
    parser.add_argument("--host", help="override FTP_HOST")
    parser.add_argument("--port", type=int, help="RemoteControl port (default from env)")

    sub = parser.add_subparsers(dest="verb", required=True)

    default_xbe = default_xbe_path()

    sub.add_parser("ping").set_defaults(func=cmd_ping)
    sub.add_parser("status").set_defaults(func=cmd_status)
    sub.add_parser("exit").set_defaults(func=cmd_exit)
    sub.add_parser("reboot").set_defaults(func=cmd_reboot)

    p = sub.add_parser("console", help="pull the Con_Printf scrollback")
    p.add_argument("-n", "--lines", type=int, default=60)
    p.set_defaults(func=cmd_console)

    p = sub.add_parser("cmd", help="run a Quake console command")
    p.add_argument("text", nargs="+")
    p.set_defaults(func=cmd_cmd)

    p = sub.add_parser("shot", help="capture the live frame")
    p.add_argument("-o", "--out", help="output .png or .bmp")
    p.set_defaults(func=cmd_shot)

    p = sub.add_parser("xbes", aliases=["list"], help="list the launcher's scanned titles")
    p.set_defaults(func=cmd_xbes)

    p = sub.add_parser("launch", help="launch a title by index or name (launcher role)")
    p.add_argument("target", nargs="?", help="index or name; bare = configured game_xbe")
    p.set_defaults(func=cmd_launch)

    p = sub.add_parser("keylog", help="show pad key edges; --clear to reset")
    p.add_argument("--clear", action="store_true")
    p.set_defaults(func=cmd_keylog)

    p = sub.add_parser("crash", help="pull the in-RAM crash dump, symbolicated")
    p.add_argument("-o", "--out")
    p.add_argument("--map", help="path to nzportable.map")
    p.set_defaults(func=cmd_crash)

    p = sub.add_parser("bootlog", help="pull the in-RAM boot milestones")
    p.add_argument("-o", "--out")
    p.set_defaults(func=cmd_bootlog)

    p = sub.add_parser("cycle", help="launch a title and report, hands-free")
    p.add_argument("target", nargs="?", default="nzportable")
    p.add_argument("--timeout", type=int, default=120)
    p.set_defaults(func=cmd_cycle)

    p = sub.add_parser("watch", help="poll until the game answers, then pull the boot log")
    p.add_argument("--timeout", type=int, default=180)
    p.set_defaults(func=cmd_watch)

    p = sub.add_parser("logs", help="pull nzp_boot.log / nzp_crash.log over FTP")
    p.add_argument("--dir", default="nzportable", help="subfolder on the console")
    p.add_argument("-o", "--out", help="where to save them")
    p.set_defaults(func=cmd_logs)

    p = sub.add_parser("symbolicate", help="resolve a crash log against the .map")
    p.add_argument("log")
    p.add_argument("--map", help="path to nzportable.map")
    p.set_defaults(func=cmd_symbolicate)

    p = sub.add_parser("deploy", help="upload the XBE (and optionally game data)")
    p.add_argument("--xbe", default=default_xbe)
    p.add_argument("--data", nargs="?", const=DATA_STAGED,
                   help="mirror game data too: bare --data sends the staged "
                        "tree (transcoded tracks, no config.cfg); a path "
                        "sends that instead")
    p.set_defaults(func=cmd_deploy)

    p = sub.add_parser("smoke", help="deploy -> wait -> screenshot -> console dump")
    p.add_argument("--xbe", default=default_xbe)
    p.add_argument("--data", nargs="?", const=DATA_STAGED,
                   help="mirror game data too: bare --data sends the staged "
                        "tree (transcoded tracks, no config.cfg); a path "
                        "sends that instead")
    p.add_argument("--no-deploy", action="store_true")
    p.add_argument("--map", help="load this map before capturing")
    p.add_argument("--settle", type=float, default=8.0, help="seconds to wait after map load")
    p.add_argument("--timeout", type=int, default=120)
    p.set_defaults(func=cmd_smoke)

    args = parser.parse_args()
    env = load_env(args.env)
    if args.host:
        env["FTP_HOST"] = args.host
    if not args.port:
        args.port = int(env.get("REMOTE_PORT", DEFAULT_PORT))

    if not env["FTP_HOST"]:
        parser.error("no console address: set FTP_HOST in xbox_deploy.env or pass --host")

    try:
        return args.func(env, args)
    except (OSError, RemoteError) + ftplib.all_errors as exc:
        print("error: %s" % exc, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
