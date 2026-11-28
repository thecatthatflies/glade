#!/bin/bash
# Make the release DMG: this project's sources at a commit plus a double-clickable installer.
# The DMG holds no game files and no Unity binaries: the sources come from `git archive` (tracked
# files only, so nothing git-ignored such as build output or game data can slip in), and the
# installer gets Unity's player from Unity and converts the player's own copy of the game.
#
# usage: tools/release/make_dmg.sh [version]    (default: git describe)
# out:   build/release/glade-<version>.dmg
set -euo pipefail
cd "$(dirname "$0")/../.."
VERSION="${1:-$(git describe --tags --always --dirty)}"
[ -z "$(git status --porcelain)" ] || echo "note: uncommitted changes are not in the DMG (it packs HEAD)"
OUT=build/release
STAGE="$OUT/stage"
rm -rf "$STAGE"; mkdir -p "$STAGE/glade"
git archive HEAD | tar -x -C "$STAGE/glade"

# A last check that nothing that looks like game content is in there.
if find "$STAGE" \( -iname '*.dll' -o -iname '*.exe' -o -iname '*.assets' -o -iname '*.resS' -o -iname '*.bnk' \
     -o -iname '*.wem' -o -iname '*.dat' -o -iname 'level[0-9]*' -o -iname 'sharedassets*' \) | grep -q .; then
  echo "refusing: game-like files in the DMG staging folder" >&2; exit 1
fi

cat > "$STAGE/install glade.command" <<'EOF'
#!/bin/bash
# Double-click to build the game for this Mac from your own copy (see "glade/README.md").
cd "$(dirname "$0")"
echo "glade: ori and the will of the wisps for macos"
GAME=$(osascript -e 'POSIX path of (choose folder with prompt "pick your copy of ori and the will of the wisps (the folder with GameAssembly.dll):")' 2>/dev/null) || { echo "cancelled."; exit 1; }
"./glade/tools/installer/install.sh" "${GAME%/}"
status=$?
[ $status -eq 0 ] && open "$HOME/Applications"
echo; read -r -p "press return to close this window. " _
exit $status
EOF
chmod +x "$STAGE/install glade.command"

cat > "$STAGE/read me.txt" <<EOF
glade $VERSION: ori and the will of the wisps for macos (unofficial port)

double-click "install glade.command" and choose your copy of the game:
the microsoft store / xbox app pc version 1.0.8978.0, copied to this mac (the folder with
GameAssembly.dll and oriandthewillofthewisps-pc_Data).

the installer needs the command line tools (xcode-select --install), rosetta 2 on apple silicon,
an internet connection (unity's mac player comes from unity, HLSLcc from github) and about
15 gb free. it builds the app into ~/Applications. nothing in this dmg comes from the game or
from unity; what you build is for you alone.

details, sources and license: "glade/README.md".
EOF

DMG="$OUT/glade-$VERSION.dmg"
rm -f "$DMG"
hdiutil create -quiet -volname "glade $VERSION" -srcfolder "$STAGE" -format UDZO -fs HFS+ "$DMG"
rm -rf "$STAGE"
echo "built $DMG ($(du -h "$DMG" | cut -f1))"
