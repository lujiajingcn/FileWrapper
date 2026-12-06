#!/usr/bin/env bash
# =============================================================================
# deploy-deps.sh - copy plugin runtime dependencies into the app directory.
#
#   Unix counterpart of deploy-deps.ps1. Reads deploy/plugin-deps.manifest (the
#   single source of truth), copies every entry that applies to this platform
#   into the app directory, and writes a runtime manifest
#   (plugin-deploy-manifest.txt) that the application reads for self-diagnosis
#   ("plugin unavailable" dialog).
#
#   Deliberately ASCII-only: same reason as the .ps1 -- avoids any locale/encoding
#   surprises in the script itself. Chinese hints come from the manifest, which is
#   UTF-8 and passed through untouched.
#
#   Usage:
#     bash deploy/deploy-deps.sh \
#        --manifest <path> --target-dir <app dir> --qt-bin <qt bin> \
#        --qt-plugins <qt plugins> --repo-root <repo root>
#
#   --ffmpeg-bin is accepted for symmetry with the .ps1 but is unused on unix:
#   FFmpeg is linked via pkg-config against system libraries, so nothing is copied.
#
#   Exit code: 0 = deployment performed (missing sources are warnings, because
#   third-party drop-in dirs may not exist on every machine and those gaps are
#   reported at runtime by the app); 1 = broken invocation.
# =============================================================================

set -u

MANIFEST=""
TARGET_DIR=""
QT_BIN=""
QT_PLUGINS=""
REPO_ROOT=""
FFMPEG_BIN=""

die() { echo "[deploy][ERROR] $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
    case "$1" in
        --manifest)   MANIFEST="${2:-}";   shift 2 ;;
        --target-dir) TARGET_DIR="${2:-}"; shift 2 ;;
        --qt-bin)     QT_BIN="${2:-}";     shift 2 ;;
        --qt-plugins) QT_PLUGINS="${2:-}"; shift 2 ;;
        --ffmpeg-bin) FFMPEG_BIN="${2:-}"; shift 2 ;;
        --repo-root)  REPO_ROOT="${2:-}";  shift 2 ;;
        *) die "unknown argument: $1" ;;
    esac
done

[ -n "$MANIFEST" ]   || die "--manifest is required"
[ -n "$TARGET_DIR" ] || die "--target-dir is required"
[ -n "$QT_BIN" ]     || die "--qt-bin is required"
[ -n "$QT_PLUGINS" ] || die "--qt-plugins is required"
[ -n "$REPO_ROOT" ]  || die "--repo-root is required"

[ -f "$MANIFEST" ] || die "manifest not found: $MANIFEST"
mkdir -p "$TARGET_DIR" || die "cannot create target dir: $TARGET_DIR"

# Qt translations live next to bin (<qt>/<ver>/gcc_64/bin -> <qt>/<ver>/gcc_64/translations).
QT_TRANSLATIONS="$(dirname "$QT_BIN")/translations"

# Runtime manifest is written with LF endings and no BOM (matches what the
# application's QTextStream UTF-8 reader expects).
RUNTIME_MANIFEST="$TARGET_DIR/plugin-deploy-manifest.txt"
: > "$RUNTIME_MANIFEST" || die "cannot write runtime manifest: $RUNTIME_MANIFEST"

copied=0
warned=0
skipped=0

# Read line by line; the last field may be empty, so use a sentinel-free approach
# with `while IFS= read -r` to preserve leading/trailing spaces before trimming.
while IFS= read -r raw || [ -n "$raw" ]; do
    line="$(printf '%s' "$raw" | sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//')"
    [ -z "$line" ] && continue
    case "$line" in //*) continue ;; esac

    # Split on '|' into at most 5 fields. `cut` keeps empty fields, which matters
    # because the hint column may legitimately be empty.
    kind="$(printf '%s' "$line" | cut -d'|' -f1 | sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//')"
    src="$(printf '%s' "$line"  | cut -d'|' -f2 | sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//')"
    dst="$(printf '%s' "$line"  | cut -d'|' -f3 | sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//')"
    hint="$(printf '%s' "$line" | cut -d'|' -f4 | sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//')"
    plat="$(printf '%s' "$line" | cut -d'|' -f5 | sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//')"

    field_count="$(printf '%s' "$line" | awk -F'|' '{print NF}')"
    [ "$field_count" -ge 3 ] || die "malformed manifest line (need kind|src|dst): $line"
    [ -n "$kind" ] && [ -n "$src" ] && [ -n "$dst" ] || die "empty field in manifest line: $line"

    # This script only runs on unix, so win32-only entries are skipped entirely --
    # they must not reach the runtime manifest, otherwise the self-check would
    # report Qt6Xml.dll as missing on every Linux run.
    if [ "$plat" = "win32" ]; then
        skipped=$((skipped + 1))
        continue
    fi
    if [ -n "$plat" ] && [ "$plat" != "unix" ]; then
        die "unknown platform '$plat' (expected win32, unix or empty): $line"
    fi

    # syslib: required at runtime but provided by the OS package manager, so there
    # is nothing to copy. Still recorded so the self-check can report it if the
    # dynamic loader cannot resolve it.
    if [ "$kind" = "syslib" ]; then
        printf '%s|%s\n' "$dst" "$hint" >> "$RUNTIME_MANIFEST"
        skipped=$((skipped + 1))
        continue
    fi

    case "$kind" in
        qt-bin)   src_path="$QT_BIN/$src" ;;
        qt-plug)  src_path="$QT_PLUGINS/$src" ;;
        qt-trans) src_path="$QT_TRANSLATIONS/$src" ;;
        ffmpeg)   src_path="$FFMPEG_BIN/$src" ;;
        repo)     src_path="$REPO_ROOT/$src" ;;
        *)        die "unknown source kind '$kind': $line" ;;
    esac

    # The runtime manifest always lists every declared file, even when the copy
    # could not be performed: the application compares it against reality and
    # reports what is actually missing (with the hint) at startup/failure time.
    printf '%s|%s\n' "$dst" "$hint" >> "$RUNTIME_MANIFEST"

    dst_path="$TARGET_DIR/$dst"
    dst_dir="$(dirname "$dst_path")"
    [ -d "$dst_dir" ] || mkdir -p "$dst_dir" || die "cannot create dir: $dst_dir"

    if [ -f "$src_path" ]; then
        cp -f "$src_path" "$dst_path" || die "cannot copy '$src_path' -> '$dst_path'"
        copied=$((copied + 1))
    else
        echo "[deploy][WARN] source missing, skipped: $src_path"
        warned=$((warned + 1))
    fi
done < "$MANIFEST"

declared="$(wc -l < "$RUNTIME_MANIFEST" | tr -d ' ')"

echo "[deploy] copied $copied file(s) to $TARGET_DIR"
echo "[deploy] declared $declared entr(ies), warnings $warned, skipped(other-platform/syslib) $skipped"
exit 0
