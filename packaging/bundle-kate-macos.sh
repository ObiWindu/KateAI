#!/usr/bin/env bash
# Bundle the latest Kate (built via Craft) with this plugin on macOS.
#
# Result in packaging/dist/:
#   kate-<ver>-macos-<arch>.dmg        # Kate.app with this plugin preinstalled
#   kate-bundle-<ver>-macos-<arch>.zip # same Kate.app, zipped
#   kateai-<ver>-macos-<arch>.zip      # this plugin only (Craft/Clang ABI)
#
# Install: open the .dmg, drag Kate.app to Applications, then enable Kate AI
# in Kate's plugin settings. ./install.sh is only needed for the plugin-only
# zip or a Kate installed some other way.
#
# Usage: packaging/bundle-kate-macos.sh [--out-dir packaging/dist] [--skip-kate]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "${ROOT}"
# GitHub macOS images export ANDROID_SDK_ROOT/ANDROID_NDK, which makes
# CraftBootstrap.isAndroid() true and produces an android-clang-arm64 ABI.
# KateAI does not build for Android: drop those markers for everything
# Craft-related in this script (also inherited by macos-build.sh below).
unset ANDROID_SDK_ROOT ANDROID_NDK
# shellcheck source=scripts/kateai-platform.sh
source "${ROOT}/scripts/kateai-platform.sh"

CRAFT_ROOT="${CRAFT_ROOT:-${HOME}/CraftRoot}"
OUT_DIR="${ROOT}/packaging/dist"
SKIP_KATE=0
PLUGIN_SO=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        --skip-kate) SKIP_KATE=1; shift ;;
        --craft-root) CRAFT_ROOT="$2"; shift 2 ;;
        --plugin-so) PLUGIN_SO="$2"; shift 2 ;;
        -h|--help) sed -n '1,12p' "$0"; exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 1 ;;
    esac
done

VERSION="$(sed -n 's/^project(kateai VERSION \([^ ]*\).*/\1/p' "${ROOT}/CMakeLists.txt" | head -1)"
VERSION="${VERSION:-1.1.0}"
ARCH="$(uname -m)"

if [[ ! -f "${CRAFT_ROOT}/craft/craftenv.sh" ]]; then
    # Non-interactive: --use-defaults answers the setup wizard prompts.
    echo "==> Bootstrapping KDE Craft into ${CRAFT_ROOT}"
    curl https://raw.githubusercontent.com/KDE/craft/master/setup/CraftBootstrap.py -o /tmp/CraftBootstrap.py
    python3 /tmp/CraftBootstrap.py --prefix "${CRAFT_ROOT}" --use-defaults
fi
if [[ ! -f "${CRAFT_ROOT}/craft/craftenv.sh" ]]; then
    echo "KDE Craft bootstrap failed for ${CRAFT_ROOT}." >&2
    echo "See https://community.kde.org/Get_Involved/development/Mac" >&2
    exit 1
fi
echo "==> Loading Craft environment"
# craftenv.sh is not written with `set -u` in mind (unbound
# CRAFT_PYTHON_BIN aborts the source); relax nounset across the source.
set +u
# shellcheck source=/dev/null
source "${CRAFT_ROOT}/craft/craftenv.sh"
set -u

if [[ "${SKIP_KATE}" -eq 0 ]]; then
    echo "==> Building latest Kate via Craft"
    craft kate
fi

echo "==> Building plugin against ${CRAFT_ROOT}"
mkdir -p "${ROOT}/artifacts-macos-tmp"
if [[ -n "${PLUGIN_SO}" && ! -f "${PLUGIN_SO}" ]]; then
    # actions/download-artifact has changed its directory layout across
    # versions. Accept the expected file plus a nested/renamed extraction
    # instead of failing the bundle because of one extra path component.
    PLUGIN_SO="$(find "${ROOT}/artifacts-macos-tmp" -type f \
        \( -name 'kateai-macos.so' -o -name 'kateai.so' \) -print 2>/dev/null | head -1 || true)"
fi
if [[ -n "${PLUGIN_SO}" && ! -f "${PLUGIN_SO}" ]]; then
    echo "WARNING: prebuilt plugin was not found under ${ROOT}/artifacts-macos-tmp; rebuilding it." >&2
    find "${ROOT}/artifacts-macos-tmp" -maxdepth 4 -type f -print >&2 2>/dev/null || true
    PLUGIN_SO=""
fi
if [[ -n "${PLUGIN_SO}" ]]; then
    cp -f "${PLUGIN_SO}" "${ROOT}/artifacts-macos-tmp/kateai.so"
    echo "==> Reusing prebuilt plugin ${PLUGIN_SO}"
else
    /usr/bin/env bash "${ROOT}/packaging/ci/macos-build.sh" --build-type Release --artifacts-dir "${ROOT}/artifacts-macos-tmp"
fi

BUILT_PLUGIN="${ROOT}/artifacts-macos-tmp/kateai.so"

# Copy the plugin into every ktexteditor directory the app bundle already has,
# creating the conventional one when Craft's layout does not provide any.
install_plugin_into_app() {
    local app="$1"
    local copied=0 dir
    local -a plugin_dirs=()
    [[ -n "${app}" && -d "${app}" ]] || return 1
    while IFS= read -r dir; do
        [[ -n "${dir}" ]] && plugin_dirs+=("${dir}")
    done < <(find "${app}/Contents" -type d -name ktexteditor -print 2>/dev/null || true)
    if [[ ${#plugin_dirs[@]} -eq 0 ]]; then
        plugin_dirs=("${app}/Contents/PlugIns/kf6/ktexteditor")
    fi
    for dir in "${plugin_dirs[@]}"; do
        mkdir -p "${dir}"
        if install -m 755 "${BUILT_PLUGIN}" "${dir}/kateai.so"; then
            # Apple Silicon requires every loadable binary to be signed. Craft
            # re-signs the bundle during packaging; sign the copy too so the
            # fallback path (injecting into an already-packaged app) is usable.
            if command -v codesign >/dev/null 2>&1; then
                codesign -s - -f "${dir}/kateai.so" >/dev/null 2>&1 || true
            fi
            copied=1
        fi
    done
    [[ "${copied}" -eq 1 ]]
}

find_kate_app() {
    local pattern="$1"
    find "${CRAFT_ROOT}/build" -type d -iname 'kate.app' -path "${pattern}" -print 2>/dev/null | head -1 || true
}

app_has_plugin() {
    [[ -n "$(find "$1" -type f -name 'kateai.so' -print -quit 2>/dev/null)" ]]
}

# A plugin that still points into CraftRoot only loads on the build machine.
# Craft fixes this for binaries present while packaging; check the fallback.
plugin_is_self_contained() {
    local plugin="$1"
    if otool -L "${plugin}" 2>/dev/null | grep -Fq "${CRAFT_ROOT}"; then
        return 1
    fi
    if otool -l "${plugin}" 2>/dev/null | grep -Fq "${CRAFT_ROOT}"; then
        return 1
    fi
    return 0
}

# Craft packages from its per-package image directory, then deploys (moves
# frameworks and plugins, rewrites library paths, signs) into its archive
# directory. The app under CraftRoot/Applications is only the install-time
# skeleton and is not what `craft --package` packages, so injecting there is
# invisible to the DMG. Install into every image before packaging so Craft
# fixes the plugin's dependencies along with Kate's own plugins.
IMAGE_APPS=0
while IFS= read -r image_app; do
    [[ -z "${image_app}" ]] && continue
    if install_plugin_into_app "${image_app}"; then
        echo "==> Installed plugin into packaging image ${image_app}"
        IMAGE_APPS=$((IMAGE_APPS + 1))
    else
        echo "WARNING: could not install the plugin into ${image_app}" >&2
    fi
done < <(find "${CRAFT_ROOT}/build" -type d -iname 'kate.app' -path '*/image-*/*' -print 2>/dev/null || true)
if [[ "${IMAGE_APPS}" -eq 0 ]]; then
    echo "WARNING: no Kate.app found in Craft's image directory; the installer may lack Kate AI." >&2
fi

echo "==> Packaging Kate installer (.dmg) via Craft"
craft --package kate

# The archive app is the deployed, signed bundle Craft used to build its DMG.
# The app under CraftRoot/Applications is only the install-time skeleton (no
# frameworks or plugins), so never ship that as an installer.
APP="$(find_kate_app '*/archive/*')"
if [[ -z "${APP}" ]]; then
    echo "ERROR: craft --package did not leave a Kate.app under ${CRAFT_ROOT}/build/*/archive." >&2
    echo "       Cannot build a plugin-included installer from the install-time skeleton." >&2
    exit 1
fi

if ! app_has_plugin "${APP}"; then
    # The image injection did not survive packaging (for example because
    # Craft refreshed the image). Inject into the deployed bundle and re-sign
    # it ad-hoc so it stays loadable.
    if install_plugin_into_app "${APP}"; then
        codesign -s - -f --deep --preserve-metadata=identifier,entitlements "${APP}" >/dev/null 2>&1 || true
        echo "==> Installed plugin into packaged app ${APP}"
        FALLBACK_PLUGIN="$(find "${APP}" -type f -name 'kateai.so' -print -quit)"
        if ! plugin_is_self_contained "${FALLBACK_PLUGIN}"; then
            echo "ERROR: ${FALLBACK_PLUGIN} still links into ${CRAFT_ROOT}; it would not load after install." >&2
            otool -L "${FALLBACK_PLUGIN}" | grep -F "${CRAFT_ROOT}" >&2 || true
            exit 1
        fi
    fi
fi
if ! app_has_plugin "${APP}"; then
    echo "ERROR: ${APP} does not contain kateai.so; refusing to ship a Kate bundle without Kate AI." >&2
    exit 1
fi
echo "==> Kate.app with Kate AI: ${APP}"

mkdir -p "${OUT_DIR}"
DMG_OUT="${OUT_DIR}/kate-${VERSION}-macos-${ARCH}.dmg"
DMG_BUILT=0
# Build the installer from the exact deployed app we verified, with the usual
# drag-to-Applications shortcut. Craft's DMG is created before we can check
# what it contains, so use ours.
STAGE="$(mktemp -d "${TMPDIR:-/tmp}/kate-dmg.XXXXXX")"
APP_NAME="$(basename "${APP}")"
if ditto "${APP}" "${STAGE}/${APP_NAME}" \
    && ln -s /Applications "${STAGE}/Applications" \
    && hdiutil create -volname "Kate" -srcfolder "${STAGE}" -ov -format UDZO "${DMG_OUT}" >/dev/null; then
    DMG_BUILT=1
    echo "==> Built plugin-included installer ${DMG_OUT}"
fi
rm -rf "${STAGE}"

if [[ "${DMG_BUILT}" -eq 0 ]]; then
    # hdiutil is part of macOS, so this only happens if the app copy or image
    # creation failed. Do not silently fall back to Craft's plugin-less DMG.
    echo "ERROR: failed to build ${DMG_OUT} from ${APP}." >&2
    exit 1
fi
rm -f "${OUT_DIR}/kateai-${VERSION}-macos-${ARCH}.zip"
(cd "${ROOT}/artifacts-macos-tmp" && zip -j "${OUT_DIR}/kateai-${VERSION}-macos-${ARCH}.zip" kateai.so)

# Keep every bundle symlink and resource fork intact with ditto, which is what
# a .app needs.
APP_ZIP="${OUT_DIR}/kate-bundle-${VERSION}-macos-${ARCH}.zip"
rm -f "${APP_ZIP}"
ditto -c -k --sequesterRsrc --keepParent "${APP}" "${APP_ZIP}"
echo "Kate.app + plugin bundle: ${APP_ZIP}"
rm -rf "${ROOT}/artifacts-macos-tmp"
ls -l "${OUT_DIR}"/kate-*-macos-*.dmg "${OUT_DIR}"/kate-*-macos-*.zip "${OUT_DIR}"/kateai-*-macos-*.zip 2>/dev/null || true
echo "Bundle ready in ${OUT_DIR}"
