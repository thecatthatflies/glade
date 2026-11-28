#!/bin/bash
# Make the release DMG: this project's sources at a commit plus a double-clickable installer.
# The DMG holds no game files and no Unity binaries: the sources come from `git archive` (tracked
# files only, so nothing git-ignored such as build output or game data can slip in), and the
# installer gets Unity's player from Unity and converts the player's own copy of the game.
#
# usage: tools/release/make_dmg.sh [version]    (default: git describe)
# out:   build/release/Glade-<version>.dmg
set -euo pipefail
cd "$(dirname "$0")/../.."
VERSION="${1:-$(git describe --tags --always --dirty)}"
[ -z "$(git status --porcelain)" ] || echo "note: uncommitted changes are not in the DMG (it packs HEAD)"
OUT=build/release
STAGE="$OUT/stage"
rm -rf "$STAGE"; mkdir -p "$STAGE/Glade"
git archive HEAD | tar -x -C "$STAGE/Glade"

# A last check that nothing that looks like game content is in there.
if find "$STAGE" \( -iname '*.dll' -o -iname '*.exe' -o -iname '*.assets' -o -iname '*.resS' -o -iname '*.bnk' \
     -o -iname '*.wem' -o -iname '*.dat' -o -iname 'level[0-9]*' -o -iname 'sharedassets*' \) | grep -q .; then
  echo "refusing: game-like files in the DMG staging folder" >&2; exit 1
fi

cat > "$STAGE/Install Glade.command" <<'EOF'
#!/bin/bash
# Double-click to build the game for this Mac from your own copy (see "Glade/README.md").
cd "$(dirname "$0")"
echo "Glade: Ori and the Will of the Wisps for macOS"
GAME=$(osascript -e 'POSIX path of (choose folder with prompt "Choose your copy of Ori and the Will of the Wisps (the folder with GameAssembly.dll):")' 2>/dev/null) || { echo "Cancelled."; exit 1; }
"./Glade/tools/installer/install.sh" "${GAME%/}"
status=$?
[ $status -eq 0 ] && open "$HOME/Applications"
echo; read -r -p "Press Return to close this window. " _
exit $status
EOF
chmod +x "$STAGE/Install Glade.command"

cat > "$STAGE/Read Me.txt" <<EOF
Glade $VERSION: Ori and the Will of the Wisps for macOS (unofficial port)

Double-click "Install Glade.command" and choose your copy of the game:
the Microsoft Store / Xbox app PC version 1.0.8978.0, copied to this Mac (the folder with
GameAssembly.dll and oriandthewillofthewisps-pc_Data).

The installer needs the Command Line Tools (xcode-select --install), Rosetta 2 on Apple silicon,
an internet connection (Unity's Mac player comes from Unity, HLSLcc from GitHub) and about
15 GB free. It builds the app into ~/Applications. Nothing in this DMG comes from the game or
from Unity; what you build is for you alone.

Details, sources and license: "Glade/README.md".
EOF

DMG="$OUT/Glade-$VERSION.dmg"
rm -f "$DMG"
hdiutil create -quiet -volname "Glade $VERSION" -srcfolder "$STAGE" -format UDZO -fs HFS+ "$DMG"
rm -rf "$STAGE"
echo "built $DMG ($(du -h "$DMG" | cut -f1))"
