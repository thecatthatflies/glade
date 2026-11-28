#!/usr/bin/env python3
"""Check that a folder is a supported, readable install of Ori and the Will of the Wisps (PC).

usage: tools/check_game.py <game folder>

The game folder is the one with GameAssembly.dll and oriandthewillofthewisps-pc_Data. The check
reads the files as they are on disk: it never decrypts, unpacks or modifies anything. It stops
the build when
  - a file is missing,
  - a file is not readable as plain data (an encrypted or protected install, which this project
    does not support and will not work around),
  - the game code is not a version this project was made for (SHA-256 of GameAssembly.dll and
    global-metadata.dat). GLADE_ALLOW_UNTESTED=1 continues anyway, with a warning.
Exit status 0 when the build may go ahead.
"""
import hashlib
import os
import sys

DATA = "oriandthewillofthewisps-pc_Data"
METADATA = f"{DATA}/il2cpp_data/Metadata/global-metadata.dat"

# Builds this project was made for, by SHA-256 of the game code and its IL2CPP metadata.
KNOWN = {
    "Microsoft Store / Xbox app 1.0.8978.0": {
        "GameAssembly.dll": "475827a37396bdfbc6678b8c430f02bcfb6fcae47162d570266911647a341a89",
        METADATA: "c3704eeaab71f0199cfda92dd209799a168bf0f9229e8eb8becd0446d52b35be",
    },
}


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def fail(msg):
    print(f"check_game: {msg}", file=sys.stderr)
    sys.exit(1)


def main():
    if len(sys.argv) != 2:
        fail("usage: tools/check_game.py <game folder>")
    game = os.path.expanduser(sys.argv[1])
    for rel in ("GameAssembly.dll", METADATA):
        if not os.path.isfile(os.path.join(game, rel)):
            fail(f"{rel} not found in {game}.\n  Point GLADE_GAME_DIR at the folder that contains "
                 f"GameAssembly.dll and {DATA} (your own installed copy of the PC game).")

    # Plain-data checks: a PE file starts with "MZ", IL2CPP metadata with 0xFAB11BAF.
    with open(os.path.join(game, "GameAssembly.dll"), "rb") as f:
        pe = f.read(2)
    with open(os.path.join(game, METADATA), "rb") as f:
        magic = f.read(4)
    if pe != b"MZ" or magic != bytes.fromhex("AF1BB1FA"):
        fail("the game files are not readable as plain data (encrypted or protected install?).\n"
             "  Only installs whose files can be read as they are on disk are supported; this "
             "project does not decrypt or bypass any copy protection.")

    hashes = {rel: sha256(os.path.join(game, rel)) for rel in ("GameAssembly.dll", METADATA)}
    for name, expected in KNOWN.items():
        if hashes == expected:
            print(f"check_game: {name}: OK")
            return
    msg = ("this copy of the game is not a version this project was made for.\n"
           f"  GameAssembly.dll     SHA-256 {hashes['GameAssembly.dll']}\n"
           f"  global-metadata.dat  SHA-256 {hashes[METADATA]}\n"
           "  Supported: " + ", ".join(KNOWN) + ".")
    if os.environ.get("GLADE_ALLOW_UNTESTED") == "1":
        print(f"check_game: warning: {msg}\n  Continuing because GLADE_ALLOW_UNTESTED=1; expect it "
              "not to work.", file=sys.stderr)
        return
    fail(msg + "\n  GLADE_ALLOW_UNTESTED=1 tries anyway.")


if __name__ == "__main__":
    main()
