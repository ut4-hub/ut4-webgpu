#!/usr/bin/env bash
# Build IoStore containers from the LOOSE cook. TWO content containers because
# file_packager caps a single preload file at 2046MB and the full content > that.
# utcontent = map/world (Environments-heavy); utcontent2 = characters+gameplay.
# Both mounted by LaunchSimplyStream.cpp Tocs[]. global holds script objects.
set -uo pipefail
UE=/mnt/vms/ss-build/UnrealEngine
COOK="$UE/UnrealTournament/Saved/Cooked/SimplyStream"
META="$COOK/UnrealTournament/Metadata"
OUT=/mnt/vms/ss-build/ut-iostore
UPAK="$UE/Engine/Binaries/Linux/UnrealPak"
PROJ="$UE/UnrealTournament/UnrealTournament.uproject"
mkdir -p "$OUT"
RESP="$OUT/PakListIoStore_utcontent.txt"
RESP2="$OUT/PakListIoStore_utcontent2.txt"
RESP3="$OUT/PakListIoStore_utcontent3.txt"
CMDS="$OUT/IoStoreCommands.txt"
: > "$RESP"; : > "$RESP2"; : > "$RESP3"
_addfiles() {  # <cook-relative dir> <respfile>
  local d="$1"; local r="$2"
  find "$COOK/$d" -type f \( -name '*.uasset' -o -name '*.uexp' -o -name '*.ubulk' -o -name '*.umap' -o -name '*.uptnl' \) 2>/dev/null | while read -r f; do
    printf '"%s" "../../../%s" -compress\n' "$f" "${f#$COOK/}" >> "$r"
  done
}
add_dir()  { _addfiles "$1" "$RESP"; }
add_dir2() { _addfiles "$1" "$RESP2"; }
add_dir3() { _addfiles "$1" "$RESP3"; }
# --- container 1: world/map (Environments dominates ~1.8G cooked) ---
add_dir "Engine/Content"
add_dir "Engine/Plugins"
add_dir "UnrealTournament/Content/RestrictedAssets/Maps"
add_dir "UnrealTournament/Content/RestrictedAssets/UI"
add_dir "UnrealTournament/Content/RestrictedAssets/Fonts"
add_dir "UnrealTournament/Content/RestrictedAssets/SlateLargeImages"
add_dir "UnrealTournament/Content/RestrictedAssets/Blueprints"
add_dir "UnrealTournament/Content/RestrictedAssets/Tutorials"
add_dir "UnrealTournament/Content/RestrictedAssets/Environments"
add_dir "UnrealTournament/Content/RestrictedAssets/Materials"
add_dir "UnrealTournament/Content/RestrictedAssets/Textures"
add_dir "UnrealTournament/Content/RestrictedAssets/Meshes"
add_dir "UnrealTournament/Content/RestrictedAssets/MaterialLayers"
add_dir "UnrealTournament/Content/RestrictedAssets/MaterialLayerAssets"
add_dir "UnrealTournament/Content/RestrictedAssets/PhysicalMaterials"
add_dir "UnrealTournament/Content/RestrictedAssets/Functions"
# --- container 2: characters + gameplay (Character dominates ~1.4G cooked) ---
add_dir2 "UnrealTournament/Content/RestrictedAssets/Character"
add_dir2 "UnrealTournament/Content/RestrictedAssets/Effects"
add_dir2 "UnrealTournament/Content/RestrictedAssets/Audio"
add_dir2 "UnrealTournament/Content/RestrictedAssets/Pickups"
add_dir2 "UnrealTournament/Content/RestrictedAssets/Proto"
add_dir2 "UnrealTournament/Content/RestrictedAssets/Monsters"
add_dir2 "UnrealTournament/Content/RestrictedAssets/Animations"
add_dir2 "UnrealTournament/Content/RestrictedAssets/CosmeticItems"
add_dir2 "UnrealTournament/Content/RestrictedAssets/ProfileItems"
add_dir2 "UnrealTournament/Content/RestrictedAssets/TestMap_Assets"
add_dir3 "UnrealTournament/Content/RestrictedAssets/Weapons"
sort -u "$RESP"  -o "$RESP"
sort -u "$RESP2" -o "$RESP2"
sort -u "$RESP3" -o "$RESP3"
echo "utcontent entries:  $(wc -l < "$RESP")"
echo "utcontent2 entries: $(wc -l < "$RESP2")"
echo "utcontent3 entries: $(wc -l < "$RESP3")"
printf -- '-Output=%s/utcontent.utoc -ContainerName=utcontent -ResponseFile=%s\n'   "$OUT" "$RESP"  >  "$CMDS"
printf -- '-Output=%s/utcontent2.utoc -ContainerName=utcontent2 -ResponseFile=%s\n' "$OUT" "$RESP2" >> "$CMDS"
printf -- '-Output=%s/utcontent3.utoc -ContainerName=utcontent3 -ResponseFile=%s\n' "$OUT" "$RESP3" >> "$CMDS"
echo "=== running UnrealPak IoStore container creation (2 containers) ==="
nix-shell /mnt/vms/ss-build/ue-cook-shell.nix --run "$UPAK $PROJ \
  -CreateGlobalContainer=$OUT/global.utoc \
  -PackageStoreManifest=$META/packagestore.manifest \
  -ScriptObjects=$META/scriptobjects.bin \
  -CookedDirectory=$COOK \
  -Commands=$CMDS \
  -unattended" 2>&1 | tail -20
echo "=== produced containers ==="
ls -la "$OUT"/*.utoc "$OUT"/*.ucas 2>/dev/null
