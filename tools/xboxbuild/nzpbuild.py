#!/usr/bin/env python3
"""nzpbuild -- build, stage and pack the NZ:P Xbox image.

Output layout:

    build/Game/                     linker output: PE, XBE, .map, .pdb
    build/Xbox/<Config>/            deployable staging, and the ISO root
    build/ISO/<Target>.iso          packed XISOs
    build/obj/nzportable/<Config>/  intermediates

Every configuration shares build/Game, so the *target name* carries the config
(nzportable_Xbox_Release) rather than the directory doing it. That is what keeps
an ISO, a .map and a deployed XBE all traceable to one build -- which matters
here because a retail console reports raw addresses and nothing else, so a crash
is only readable against the symbols that shipped with that exact image.

Verbs:

    build   msbuild the vcxproj (also stages default.xbe/default.map)
    stage   mirror the game data into the staging dir, transcoding
            tracks/*.mp3 to Xbox ADPCM .wav (the console has no MP3 decoder)
    iso     pack the staging dir into build/ISO/<Target>.iso
    all     build -> stage -> iso
    paths   print the resolved layout
    clean   remove build/ (or just one configuration)

Game data comes from --data, or NZP_DATA in the environment, or NZP_DATA in
xbox_deploy.env -- the same file nzpremote.py reads.

Stdlib only; no pip install on a dev box that just wants to build a game.
"""

import argparse
import os
import shutil
import subprocess
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

# ---------------------------------------------------------------------------
# Layout -- the single source of truth for where things go. Makefile.xbox and
# nzportable.vcxproj both reproduce this; `paths` exists so a mismatch is easy
# to spot rather than something you discover by deploying a stale XBE.
# ---------------------------------------------------------------------------
BUILD_DIR = os.path.join(REPO_ROOT, "Build")
GAME_DIR = os.path.join(BUILD_DIR, "Game")
XBOX_DIR = os.path.join(BUILD_DIR, "Xbox")
ISO_DIR = os.path.join(BUILD_DIR, "ISO")
OBJ_DIR = os.path.join(BUILD_DIR, "obj", "nzportable")

CONFIGS = ("Debug", "Release")
DEFAULT_CONFIG = "Release"

PROJECT = os.path.join(REPO_ROOT, "nzportable.vcxproj")
ENV_FILE = os.path.join(REPO_ROOT, "xbox_deploy.env")

EXIT_OK = 0
EXIT_FAIL = 1
EXIT_SKIP = 2


def target_name(config):
    """Config -> the TargetName the vcxproj and Makefile both emit."""
    if config not in CONFIGS:
        raise ValueError("unknown configuration %r (want one of: %s)"
                         % (config, ", ".join(CONFIGS)))
    return "nzportable_Xbox_" + config


def stage_dir(config):
    return os.path.join(XBOX_DIR, config)


def iso_path(config):
    return os.path.join(ISO_DIR, target_name(config) + ".iso")


def game_xbe(config):
    return os.path.join(GAME_DIR, target_name(config) + ".xbe")


def game_map(config):
    return os.path.join(GAME_DIR, target_name(config) + ".map")


# ---------------------------------------------------------------------------
# Environment
# ---------------------------------------------------------------------------

def load_env():
    """Parse xbox_deploy.env: KEY=VALUE, # comments."""
    values = {}
    if not os.path.isfile(ENV_FILE):
        return values
    with open(ENV_FILE, "r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            key, _, value = line.partition("=")
            values[key.strip()] = value.strip()
    return values


def resolve_data_dir(explicit):
    """Where the nzp/ game data lives: --data, then NZP_DATA, then the env file."""
    for candidate in (explicit, os.environ.get("NZP_DATA"), load_env().get("NZP_DATA")):
        if candidate:
            return os.path.abspath(os.path.expanduser(candidate))
    return None


def find_msbuild():
    explicit = os.environ.get("MSBUILD")
    if explicit and os.path.isfile(explicit):
        return explicit

    vswhere = os.path.join(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"),
                           "Microsoft Visual Studio", "Installer", "vswhere.exe")
    if os.path.isfile(vswhere):
        try:
            out = subprocess.check_output(
                [vswhere, "-latest", "-requires", "Microsoft.Component.MSBuild",
                 "-find", r"MSBuild\**\Bin\MSBuild.exe"],
                stderr=subprocess.DEVNULL, text=True)
            for line in out.splitlines():
                line = line.strip()
                if line and os.path.isfile(line):
                    return line
        except (subprocess.CalledProcessError, OSError):
            pass

    return shutil.which("msbuild")


def find_xdvdfs():
    rxdk = os.environ.get("RXDK_LIBS", r"C:\Program Files (x86)\RXDK\xbox")
    candidate = os.path.join(rxdk, "bin", "xdvdfs.exe")
    if os.path.isfile(candidate):
        return candidate
    return shutil.which("xdvdfs")


def find_ffmpeg():
    return shutil.which("ffmpeg")


def find_xbadpcmencode():
    rxdk = os.environ.get("RXDK_LIBS", r"C:\Program Files (x86)\RXDK\xbox")
    candidate = os.path.join(rxdk, "bin", "xbadpcmencode.exe")
    if os.path.isfile(candidate):
        return candidate
    return shutil.which("xbadpcmencode")


# ---------------------------------------------------------------------------
# Track transcode -- the console has no MP3 decoder, but its APU decodes Xbox
# ADPCM in hardware, so tracks/*.mp3 become ADPCM .wav at stage time. The
# assets repo keeps its mp3s; only the staged image differs.
# ---------------------------------------------------------------------------
TRACK_CACHE = os.path.join(BUILD_DIR, "obj", "tracks")


def transcode_track(ffmpeg, encoder, src_mp3, cache_wav):
    """mp3 -> 44.1k stereo PCM -> Xbox ADPCM, cached on source mtime."""
    if (os.path.isfile(cache_wav)
            and os.path.getmtime(cache_wav) >= os.path.getmtime(src_mp3)):
        return True

    os.makedirs(os.path.dirname(cache_wav), exist_ok=True)
    tmp = cache_wav + ".pcm.tmp.wav"
    try:
        # forcing the rate and channel count keeps the console-side packet
        # arithmetic constant (72-byte blocks / 64 samples)
        if subprocess.run([ffmpeg, "-y", "-v", "error", "-i", src_mp3,
                           "-ar", "44100", "-ac", "2", "-c:a", "pcm_s16le",
                           tmp]).returncode != 0:
            return False
        if subprocess.run([encoder, tmp, cache_wav],
                          stdout=subprocess.DEVNULL).returncode != 0:
            return False
    finally:
        if os.path.isfile(tmp):
            os.remove(tmp)

    return os.path.isfile(cache_wav)


def stage_transform_tracks(out):
    """Replace tracks/**.mp3 in the staged tree with cached ADPCM .wav.

    Also drops the .ogg twins -- the engine's track path is hardcoded .mp3
    (snd_music.c), so they were never reachable and only pad the ISO.
    """
    tracks = os.path.join(out, "nzp", "tracks")
    if not os.path.isdir(tracks):
        return True

    ffmpeg = find_ffmpeg()
    encoder = find_xbadpcmencode()
    if not ffmpeg or not encoder:
        print("track transcode needs ffmpeg%s%s -- staged tree still has mp3s"
              % ("" if ffmpeg else " (missing)",
                 "" if encoder else " and RXDK's xbadpcmencode (missing)"),
              file=sys.stderr)
        return False

    failed = []
    done = 0
    for root, _dirs, files in os.walk(tracks):
        for name in files:
            path = os.path.join(root, name)
            stem, ext = os.path.splitext(name)
            ext = ext.lower()
            if ext == ".ogg":
                os.remove(path)
                continue
            if ext != ".mp3":
                continue
            rel = os.path.relpath(path, tracks)
            cache = os.path.join(TRACK_CACHE, os.path.splitext(rel)[0] + ".wav")
            if transcode_track(ffmpeg, encoder, path, cache):
                shutil.copy2(cache, os.path.join(root, stem + ".wav"))
                os.remove(path)
                done += 1
            else:
                failed.append(rel)

    if failed:
        print("transcode FAILED for: %s" % ", ".join(failed), file=sys.stderr)
        return False

    print("transcoded %d tracks to Xbox ADPCM" % done)
    return True


# ---------------------------------------------------------------------------
# Verbs
# ---------------------------------------------------------------------------

def do_build(args):
    msbuild = find_msbuild()
    if not msbuild:
        print("msbuild not found -- set MSBUILD or run from a developer prompt",
              file=sys.stderr)
        return EXIT_SKIP

    cmd = [msbuild, PROJECT,
           "/p:Configuration=" + args.config,
           "/p:Platform=Win32",
           "/t:" + ("Rebuild" if args.rebuild else "Build"),
           "/v:minimal", "/nologo"]

    print("building %s ..." % args.config)
    result = subprocess.run(cmd, cwd=REPO_ROOT)
    if result.returncode != 0:
        print("build FAILED", file=sys.stderr)
        return EXIT_FAIL

    # The vcxproj's post-build stages default.xbe and default.map itself, so a
    # plain `build` already leaves a deployable directory behind.
    xbe = os.path.join(stage_dir(args.config), "default.xbe")
    if os.path.isfile(xbe):
        print("staged -> %s (%.1f MB)" % (xbe, os.path.getsize(xbe) / 1048576.0))
    return EXIT_OK


def do_stage(args):
    """Mirror the game data alongside the already-staged XBE."""
    out = stage_dir(args.config)
    if not os.path.isfile(os.path.join(out, "default.xbe")):
        print("no default.xbe in %s -- build first" % out, file=sys.stderr)
        return EXIT_FAIL

    data = resolve_data_dir(args.data)
    if not data:
        print("no game data location: pass --data, or set NZP_DATA in the "
              "environment or xbox_deploy.env", file=sys.stderr)
        return EXIT_SKIP
    if not os.path.isdir(data):
        print("game data directory does not exist: %s" % data, file=sys.stderr)
        return EXIT_FAIL

    # Names that must never reach the console, at any depth.
    #   default.xbe/map: a stale one in the data dir would overwrite the build
    #     that was just made -- silently deploying the wrong image.
    #   config.cfg: the console's own saved settings. The data set ships a
    #     stale one (3DS binds, no vid_maxres), and FATX is case-insensitive,
    #     so every push clobbered whatever the player had saved -- which is
    #     exactly the "settings don't survive" report.
    skip = ("default.xbe", "default.map", "config.cfg")

    def ignore_skipped(_dir, names):
        return [n for n in names if n.lower() in skip]

    copied = 0
    for entry in sorted(os.listdir(data)):
        src = os.path.join(data, entry)
        dst = os.path.join(out, entry)
        if entry.lower() in skip:
            continue
        if os.path.isdir(src):
            if os.path.isdir(dst):
                shutil.rmtree(dst)
            shutil.copytree(src, dst, ignore=ignore_skipped)
        else:
            shutil.copy2(src, dst)
        copied += 1

    print("mirrored %d entries from %s -> %s" % (copied, data, out))

    if not stage_transform_tracks(out):
        return EXIT_FAIL

    return EXIT_OK


def do_iso(args):
    xdvdfs = find_xdvdfs()
    if not xdvdfs:
        print("xdvdfs.exe not found -- set RXDK_LIBS", file=sys.stderr)
        return EXIT_SKIP

    out = stage_dir(args.config)
    if not os.path.isfile(os.path.join(out, "default.xbe")):
        print("no default.xbe in %s -- build first" % out, file=sys.stderr)
        return EXIT_FAIL

    os.makedirs(ISO_DIR, exist_ok=True)
    iso = iso_path(args.config)

    result = subprocess.run([xdvdfs, "pack", out, iso],
                            cwd=REPO_ROOT, stdout=subprocess.DEVNULL)
    if result.returncode != 0 or not os.path.isfile(iso):
        print("xdvdfs pack FAILED", file=sys.stderr)
        return EXIT_FAIL

    print("packed -> %s (%.1f MB)" % (iso, os.path.getsize(iso) / 1048576.0))
    return EXIT_OK


def do_all(args):
    for step in (do_build, do_stage, do_iso):
        code = step(args)
        if code != EXIT_OK:
            return code
    return EXIT_OK


def do_paths(args):
    config = args.config
    data = resolve_data_dir(args.data)

    # Each row carries what to probe for existence separately from what to
    # display: the brace-expanded forms below are not real paths, so testing
    # the displayed string would report "missing" for artefacts that are
    # sitting right there.
    rows = [
        ("config", config, None),
        ("target", target_name(config), None),
        ("project", PROJECT, PROJECT),
        ("game", os.path.join(GAME_DIR, target_name(config) + ".{exe,xbe,map,pdb}"),
         game_xbe(config)),
        ("stage", os.path.join(stage_dir(config), "default.{xbe,map}"),
         os.path.join(stage_dir(config), "default.xbe")),
        ("iso", iso_path(config), iso_path(config)),
        ("objects", os.path.join(OBJ_DIR, config), os.path.join(OBJ_DIR, config)),
        ("data", data or "(unset: see --data / NZP_DATA)", data),
    ]

    width = max(len(name) for name, _, _ in rows)
    for name, value, probe in rows:
        mark = ""
        if probe:
            mark = "  [ok]" if os.path.exists(probe) else "  [missing]"
        print("%-*s  %s%s" % (width, name, value, mark))
    return EXIT_OK


def do_clean(args):
    targets = [BUILD_DIR] if args.all else [
        os.path.join(OBJ_DIR, args.config),
        stage_dir(args.config),
    ]
    for path in targets:
        if os.path.isdir(path):
            shutil.rmtree(path)
            print("removed %s" % path)
        else:
            print("absent  %s" % path)
    return EXIT_OK


def main():
    # -c/--data live on a shared parent so they are accepted on either side of
    # the verb. "nzpbuild --data X iso" and "nzpbuild iso --data X" both read
    # naturally, and having one of them error is a pointless papercut.
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("-c", "--config", default=DEFAULT_CONFIG, choices=CONFIGS,
                        help="build configuration (default: %s)" % DEFAULT_CONFIG)
    common.add_argument("--data", help="directory containing nzp/ (overrides NZP_DATA)")

    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        parents=[common])

    sub = parser.add_subparsers(dest="verb")

    p = sub.add_parser("build", parents=[common], help="msbuild the project and stage the XBE")
    p.add_argument("--rebuild", action="store_true", help="full rebuild")
    p.set_defaults(func=do_build)

    sub.add_parser("stage", parents=[common],
                   help="mirror the game data into the staging dir").set_defaults(func=do_stage)
    sub.add_parser("iso", parents=[common],
                   help="pack the staging dir into an XISO").set_defaults(func=do_iso)
    sub.add_parser("paths", parents=[common],
                   help="print the resolved layout").set_defaults(func=do_paths)

    p = sub.add_parser("all", parents=[common], help="build -> stage -> iso")
    p.add_argument("--rebuild", action="store_true", help="full rebuild")
    p.set_defaults(func=do_all)

    p = sub.add_parser("clean", parents=[common], help="remove build outputs")
    p.add_argument("--all", action="store_true", help="remove all of build/, every config")
    p.set_defaults(func=do_clean)

    args = parser.parse_args()
    if not getattr(args, "verb", None):
        parser.print_help()
        return EXIT_OK
    if not hasattr(args, "rebuild"):
        args.rebuild = False

    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
