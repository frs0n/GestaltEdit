#!/bin/bash
set -euo pipefail
if [ "$#" -ne 2 ]; then
  echo "Usage: $0 <archive.xcarchive> <output.ipa>" >&2
  exit 2
fi
archive="$1"
output="$2"
case "$output" in /*) ;; *) output="$PWD/$output" ;; esac
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/Payload"
cp -R "$archive/Products/Applications/GestaltEdit.app" "$work/Payload/"
app="$work/Payload/GestaltEdit.app"
bundle_id=$(/usr/libexec/PlistBuddy -c 'Print CFBundleIdentifier' "$app/Info.plist")
/usr/bin/python3 - "$work/entitlements.plist" "$bundle_id" <<'PY'
import plistlib, sys
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'com.apple.security.application-groups': ['group.' + sys.argv[2]]}, f)
PY
while IFS= read -r -d '' item; do
  codesign --force --sign - "$item"
done < <(find "$app" -type f \( -name '*.dylib' -o -name '*.so' \) -print0)
while IFS= read -r -d '' item; do
  codesign --force --sign - "$item"
done < <(find "$app" -depth -type d -name '*.framework' -print0)
while IFS= read -r -d '' item; do
  codesign --force --sign - --entitlements "$work/entitlements.plist" "$item"
done < <(find "$app" -depth -mindepth 1 -type d \( -name '*.appex' -o -name '*.app' \) -print0)
codesign --force --sign - --entitlements "$work/entitlements.plist" "$app"
codesign --verify --strict "$app"
mkdir -p "$(dirname "$output")"
(cd "$work" && zip -qry "$output" Payload)
