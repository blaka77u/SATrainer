#!/data/data/com.termux/files/usr/bin/sh
# Usage: sh patch_apk.sh GAME.zip libSATrainer.so [OUT.apk]
# Needs ~3x the APK size of free space. Afterwards: align + sign the result (MT Manager / apksigner).
set -e
SRC="$1"; MOD="$2"; OUT="${3:-$HOME/GTA_SA_patched.apk}"
W="$HOME/patchwork"; rm -rf "$W"; mkdir -p "$W"; cd "$W"
unzip -o "$SRC" lib/arm64-v8a/libGame.so -d "$W"
patchelf --add-needed libSATrainer.so lib/arm64-v8a/libGame.so
cp "$MOD" lib/arm64-v8a/libSATrainer.so
cp "$SRC" "$OUT"
zip -d "$OUT" "META-INF/*" || true
zip -0 "$OUT" lib/arm64-v8a/libGame.so lib/arm64-v8a/libSATrainer.so
echo "Done: $OUT (unsigned). Sign it, then uninstall the old game and install this."
