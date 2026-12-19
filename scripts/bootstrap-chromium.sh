#!/usr/bin/env bash
# Reproducible bootstrap script to build branded `Chromium RTCI` (`out/Rtci`)
# and/or side-by-side Stock Chromium (`out/Stock`) from a single Chromium checkout.
#
# Prerequisites:
#   - depot_tools on PATH (`fetch`, `gclient`, `gn`, `autoninja`)
#   - Rust toolchain (`cargo`, `rustc` >= 1.89)
#   - Xcode + `libtool` + `sips` (on macOS)
#   - Sufficient disk space (~60 GB for Chromium checkout + build)
#
# Usage:
#   # Reproduce the exact branded Chromium RTCI.app (with H.264/AAC + DMG):
#   ./scripts/bootstrap-chromium.sh --rtci-only --chrome-only --proprietary-codecs --dmg --jobs 6
#
#   # Build Stock vs chromium-rtci Content Shell side-by-side for benchmarking:
#   ./scripts/bootstrap-chromium.sh --content-shell-only --jobs 6
#
# Options:
#   --checkout-dir <dir>     Chromium checkout directory (default: ./chromium)
#   --jobs, -j <n>           Parallel ninja jobs (default: autoninja default)
#   --skip-fetch             Skip `fetch` / `gclient runhooks` (reuse existing checkout)
#   --rtci-only              Only configure & build `out/Rtci` (skip `out/Stock`)
#   --chrome-only            Build only the full `chrome` browser target
#   --content-shell-only     Build only `content_shell` (fast benchmark builds)
#   --proprietary-codecs     Enable H.264/AAC/MP4 (`proprietary_codecs = true`, `ffmpeg_branding = "Chrome"`)
#   --no-branding            Skip Chromium RTCI icon kit & `0002-chrome-rtci-whats-new-and-branding.patch`
#   --sign-id <identity>     macOS Developer ID signing identity (inside-out signing + hardened runtime)
#   --dmg                    Package `Chromium-RTCI-macOS-arm64.dmg` (macOS, requires full `chrome` build)
#   --install                Install `Chromium RTCI.app` into `/Applications/` (macOS)

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CHECKOUT_DIR="${REPO_ROOT}/chromium"
CARGO_JOBS="${CARGO_BUILD_JOBS:-4}"
NINJA_JOBS=""
SKIP_FETCH=0
RTCI_ONLY=0
PROPRIETARY_CODECS=0
APPLY_BRANDING=1
SIGN_ID=""
MAKE_DMG=0
INSTALL_APP=0
TARGETS=("chrome" "content_shell")

while [[ $# -gt 0 ]]; do
  case "$1" in
    --checkout-dir)
      CHECKOUT_DIR="$2"
      shift 2
      ;;
    --jobs|-j)
      NINJA_JOBS="$2"
      shift 2
      ;;
    --skip-fetch)
      SKIP_FETCH=1
      shift
      ;;
    --rtci-only)
      RTCI_ONLY=1
      shift
      ;;
    --chrome-only)
      TARGETS=("chrome")
      shift
      ;;
    --content-shell-only)
      TARGETS=("content_shell")
      shift
      ;;
    --proprietary-codecs)
      PROPRIETARY_CODECS=1
      shift
      ;;
    --no-branding)
      APPLY_BRANDING=0
      shift
      ;;
    --sign-id)
      SIGN_ID="$2"
      shift 2
      ;;
    --dmg)
      MAKE_DMG=1
      shift
      ;;
    --install)
      INSTALL_APP=1
      shift
      ;;
    -h|--help)
      sed -n '2,32p' "$0"
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 1
      ;;
  esac
done

require_cmd() {
  if ! command -v "$1" >/dev/null 2>&1; then
    echo "ERROR: Required tool '$1' not found on PATH." >&2
    exit 1
  fi
}

require_cmd cargo
require_cmd git
require_cmd python3

IS_MAC=0
if [[ "$(uname -s)" == "Darwin" ]]; then
  IS_MAC=1
fi

echo "==> [1/7] Building librtci_chromium_bridge.a (release, CARGO_BUILD_JOBS=${CARGO_JOBS})"
if [[ "${IS_MAC}" -eq 1 ]]; then
  CARGO_BUILD_JOBS="${CARGO_JOBS}" MACOSX_DEPLOYMENT_TARGET=13.0 cargo build \
    --manifest-path "${REPO_ROOT}/rtci-chromium-bridge/Cargo.toml" \
    --release --lib
else
  CARGO_BUILD_JOBS="${CARGO_JOBS}" cargo build \
    --manifest-path "${REPO_ROOT}/rtci-chromium-bridge/Cargo.toml" \
    --release --lib
fi

BRIDGE_LIB="${REPO_ROOT}/rtci-chromium-bridge/target/release/librtci_chromium_bridge.a"
if [[ ! -f "${BRIDGE_LIB}" ]]; then
  echo "ERROR: Expected staticlib not found at ${BRIDGE_LIB}" >&2
  exit 1
fi
echo "    Built staticlib: ${BRIDGE_LIB} ($(du -h "${BRIDGE_LIB}" | awk '{print $1}'))"

if [[ "${SKIP_FETCH}" -eq 0 ]]; then
  require_cmd fetch
  require_cmd gclient
  if [[ ! -d "${CHECKOUT_DIR}/src" ]]; then
    echo "==> [2/7] Fetching Chromium (shallow, --nohooks --no-history) into ${CHECKOUT_DIR}"
    mkdir -p "${CHECKOUT_DIR}"
    (
      cd "${CHECKOUT_DIR}"
      fetch --nohooks --no-history chromium
    )
  else
    echo "==> [2/7] Using existing Chromium checkout at ${CHECKOUT_DIR}/src"
  fi
  echo "==> Running gclient runhooks..."
  (
    cd "${CHECKOUT_DIR}/src"
    gclient runhooks
  )
else
  echo "==> [2/7] Skipping Chromium fetch (--skip-fetch)"
fi

SRC_DIR="${CHECKOUT_DIR}/src"
if [[ ! -d "${SRC_DIR}" ]]; then
  echo "ERROR: Chromium source tree not found at ${SRC_DIR}" >&2
  exit 1
fi

echo "==> [3/7] Overlaying //third_party/rtci into ${SRC_DIR}/third_party/rtci"
RTCI_DEST="${SRC_DIR}/third_party/rtci"
mkdir -p "${RTCI_DEST}/prebuilt"
cp "${REPO_ROOT}/gn/third_party/rtci/BUILD.gn" "${RTCI_DEST}/BUILD.gn"
cp "${REPO_ROOT}/gn/third_party/rtci/build_cargo_bridge.py" "${RTCI_DEST}/build_cargo_bridge.py"
cp "${REPO_ROOT}/gn/third_party/rtci/rtci_peer_connection_impl.h" "${RTCI_DEST}/rtci_peer_connection_impl.h"
cp "${REPO_ROOT}/gn/third_party/rtci/rtci_peer_connection_impl.cc" "${RTCI_DEST}/rtci_peer_connection_impl.cc"
cp "${REPO_ROOT}/gn/third_party/rtci/rtci_whats_new_icon.h" "${RTCI_DEST}/rtci_whats_new_icon.h"
chmod +x "${RTCI_DEST}/build_cargo_bridge.py"
rm -rf "${RTCI_DEST}/include" "${RTCI_DEST}/cpp"
cp -R "${REPO_ROOT}/rtci-chromium-bridge/include" "${RTCI_DEST}/include"
cp -R "${REPO_ROOT}/rtci-chromium-bridge/cpp" "${RTCI_DEST}/cpp"
cp "${BRIDGE_LIB}" "${RTCI_DEST}/prebuilt/librtci_chromium_bridge.a"

if [[ "${IS_MAC}" -eq 1 ]]; then
  echo "    Preparing Mach-O archive (localizing _rust_eh_personality + marking symbols N_PEXT hidden)"
  LLVM_BIN="${SRC_DIR}/third_party/llvm-build/Release+Asserts/bin"
  "${LLVM_BIN}/llvm-objcopy" --localize-symbol=_rust_eh_personality "${RTCI_DEST}/prebuilt/librtci_chromium_bridge.a"
  python3 - "${RTCI_DEST}/prebuilt/librtci_chromium_bridge.a" "${LLVM_BIN}/llvm-ar" <<'PYEOF'
import os, shutil, struct, subprocess, sys, tempfile

archive, llvm_ar = sys.argv[1], sys.argv[2]
tmp = tempfile.mkdtemp(prefix="rtci_hide_macho_")
try:
    subprocess.check_call([llvm_ar, "x", archive], cwd=tmp)
    patched = 0
    for fn in os.listdir(tmp):
        if fn.startswith("__.SYMDEF"):
            continue
        p = os.path.join(tmp, fn)
        if not os.path.isfile(p):
            continue
        data = bytearray(open(p, "rb").read())
        if len(data) < 32 or struct.unpack_from("<I", data, 0)[0] != 0xFEEDFACF:
            continue
        ncmds = struct.unpack_from("<I", data, 16)[0]
        off = 32
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from("<II", data, off)
            if cmd == 0x2:  # LC_SYMTAB
                symoff, nsyms, _, _ = struct.unpack_from("<IIII", data, off + 8)
                for i in range(nsyms):
                    eoff = symoff + i * 16
                    n_type = data[eoff + 4]
                    n_value = struct.unpack_from("<Q", data, eoff + 8)[0]
                    is_defined = (n_type & 0x0E) != 0
                    is_common = (n_type & 0x0E) == 0 and n_value != 0
                    if (n_type & 0xE0) == 0 and (n_type & 0x01) == 0x01 and (is_defined or is_common) and (n_type & 0x10) == 0:
                        data[eoff + 4] = n_type | 0x10
                        patched += 1
            off += cmdsize
        open(p, "wb").write(data)
    os.remove(archive)
    members = sorted(
        f for f in os.listdir(tmp)
        if os.path.isfile(os.path.join(tmp, f)) and not f.startswith("__.SYMDEF")
    )
    subprocess.check_call(["libtool", "-static", "-o", archive] + members, cwd=tmp)
    print(f"    Marked {patched} Mach-O symbols N_PEXT (hidden) and re-indexed with libtool -static")
finally:
    shutil.rmtree(tmp)
PYEOF
fi

echo "==> [4/7] Applying numbered patches from ${REPO_ROOT}/patches/0*.patch"
shopt -s nullglob
PATCHES=("${REPO_ROOT}/patches"/0*.patch)
for p in "${PATCHES[@]}"; do
  base="$(basename "${p}")"
  if [[ "${APPLY_BRANDING}" -eq 0 && "${base}" == 0002-* ]]; then
    echo "    Skipping ${base} (--no-branding)"
    continue
  fi
  echo "    Applying ${base}"
  if git -C "${SRC_DIR}" apply --check "${p}" 2>/dev/null; then
    git -C "${SRC_DIR}" apply "${p}"
  else
    echo "    (already applied or skipped: ${base})"
  fi
done
shopt -u nullglob

if [[ "${APPLY_BRANDING}" -eq 1 && -d "${REPO_ROOT}/assets" ]]; then
  echo "==> [5/7] Installing Chromium RTCI icon assets (app, WebUI, SVGs, wordmarks, favicons)"
  THEME_DIR="${SRC_DIR}/chrome/app/theme"
  BRAND_DIR="${REPO_ROOT}/assets/brand"
  if [[ "${IS_MAC}" -eq 1 ]]; then
    cp "${REPO_ROOT}/assets/app.icns" "${THEME_DIR}/chromium/mac/app.icns"
    cp "${REPO_ROOT}/assets/Assets.car" "${THEME_DIR}/chromium/mac/Assets.car"
  fi
  if [[ -d "${BRAND_DIR}" ]]; then
    for sz in 16 24 48 64 128 256; do
      cp "${BRAND_DIR}/icon_${sz}.png" "${THEME_DIR}/chromium/product_logo_${sz}.png"
    done
    cp "${BRAND_DIR}/product_logo_22_mono.png" "${THEME_DIR}/chromium/product_logo_22_mono.png"
    cp "${BRAND_DIR}/product_logo.svg" "${THEME_DIR}/chromium/product_logo.svg"
    cp "${BRAND_DIR}/product_logo_animation.svg" "${THEME_DIR}/chromium/product_logo_animation.svg"

    for sz in 24 48 64 128 256; do
      cp "${BRAND_DIR}/icon_${sz}.png" "${THEME_DIR}/chromium/linux/product_logo_${sz}.png"
    done
    cp "${BRAND_DIR}/icon_16.png" "${THEME_DIR}/default_100_percent/chromium/linux/product_logo_16.png"
    cp "${BRAND_DIR}/icon_32.png" "${THEME_DIR}/default_100_percent/chromium/linux/product_logo_32.png"
    cp "${BRAND_DIR}/icon_600.png" "${THEME_DIR}/chromium/win/tiles/Logo.png"
    cp "${BRAND_DIR}/icon_176.png" "${THEME_DIR}/chromium/win/tiles/SmallLogo.png"

    cp "${BRAND_DIR}/icon_16.png"          "${THEME_DIR}/default_100_percent/chromium/product_logo_16.png"
    cp "${BRAND_DIR}/icon_32.png"          "${THEME_DIR}/default_100_percent/chromium/product_logo_32.png"
    cp "${BRAND_DIR}/icon_16.png"          "${THEME_DIR}/default_100_percent/common/favicon_ntp.png"
    cp "${BRAND_DIR}/name_22_1x.png"       "${THEME_DIR}/default_100_percent/chromium/product_logo_name_22.png"
    cp "${BRAND_DIR}/name_22_white_1x.png" "${THEME_DIR}/default_100_percent/chromium/product_logo_name_22_white.png"
    cp "${BRAND_DIR}/icon_32.png"          "${THEME_DIR}/default_200_percent/chromium/product_logo_16.png"
    cp "${BRAND_DIR}/icon_64.png"          "${THEME_DIR}/default_200_percent/chromium/product_logo_32.png"
    cp "${BRAND_DIR}/icon_32.png"          "${THEME_DIR}/default_200_percent/common/favicon_ntp.png"
    cp "${BRAND_DIR}/name_22_2x.png"       "${THEME_DIR}/default_200_percent/chromium/product_logo_name_22.png"
    cp "${BRAND_DIR}/name_22_white_2x.png" "${THEME_DIR}/default_200_percent/chromium/product_logo_name_22_white.png"

    COMP_RES="${SRC_DIR}/components/resources"
    cp "${BRAND_DIR}/icon_16.png"               "${COMP_RES}/default_100_percent/chromium/favicon_product.png"
    cp "${BRAND_DIR}/version_logo_1x.png"       "${COMP_RES}/default_100_percent/chromium/product_logo.png"
    cp "${BRAND_DIR}/version_logo_white_1x.png" "${COMP_RES}/default_100_percent/chromium/product_logo_white.png"
    cp "${BRAND_DIR}/icon_32.png"               "${COMP_RES}/default_200_percent/chromium/favicon_product.png"
    cp "${BRAND_DIR}/version_logo_2x.png"       "${COMP_RES}/default_200_percent/chromium/product_logo.png"
    cp "${BRAND_DIR}/version_logo_white_2x.png" "${COMP_RES}/default_200_percent/chromium/product_logo_white.png"

    cp "${BRAND_DIR}/refresh_showcase_illustration_chromium.png" \
       "${SRC_DIR}/chrome/browser/resources/intro/images/refresh_showcase_illustration_chromium.png"
  fi
else
  echo "==> [5/7] Skipping Chromium RTCI branding icons (--no-branding)"
fi

require_cmd gn
require_cmd autoninja

echo "==> [6/7] Configuring GN out directories"
CODEC_ARGS=""
if [[ "${PROPRIETARY_CODECS}" -eq 1 ]]; then
  CODEC_ARGS=$'proprietary_codecs = true\nffmpeg_branding = "Chrome"\n'
fi

mkdir -p "${SRC_DIR}/out/Rtci"
cat > "${SRC_DIR}/out/Rtci/args.gn" <<EOF
is_debug = false
dcheck_always_on = false
symbol_level = 0
blink_symbol_level = 0
v8_symbol_level = 0
is_component_build = false
use_siso = false
use_rtci_webrtc = true
rtci_bridge_prebuilt_dir = "//third_party/rtci/prebuilt"
${CODEC_ARGS}
EOF

if [[ "${RTCI_ONLY}" -eq 0 ]]; then
  mkdir -p "${SRC_DIR}/out/Stock"
  cat > "${SRC_DIR}/out/Stock/args.gn" <<EOF
is_debug = false
dcheck_always_on = false
symbol_level = 0
blink_symbol_level = 0
v8_symbol_level = 0
is_component_build = false
use_siso = false
use_rtci_webrtc = false
${CODEC_ARGS}
EOF
fi

(
  cd "${SRC_DIR}"
  if [[ "${RTCI_ONLY}" -eq 0 ]]; then
    gn gen out/Stock
  fi
  gn gen out/Rtci
)

echo "==> [7/7] Building targets (${TARGETS[*]})"
NINJA_ARGS=()
if [[ -n "${NINJA_JOBS}" ]]; then
  NINJA_ARGS+=("-j" "${NINJA_JOBS}")
fi

(
  cd "${SRC_DIR}"
  if [[ "${RTCI_ONLY}" -eq 0 ]]; then
    autoninja "${NINJA_ARGS[@]}" -C out/Stock "${TARGETS[@]}"
  fi
  autoninja "${NINJA_ARGS[@]}" -C out/Rtci "${TARGETS[@]}"
)

# Optional macOS signing, DMG packaging, and /Applications install
APP_NAME="Chromium RTCI.app"
if [[ "${APPLY_BRANDING}" -eq 0 ]]; then
  APP_NAME="Chromium.app"
fi
BUILT_APP="${SRC_DIR}/out/Rtci/${APP_NAME}"

if [[ "${IS_MAC}" -eq 1 && -d "${BUILT_APP}" ]]; then
  DIST_DIR="${REPO_ROOT}/dist"
  mkdir -p "${DIST_DIR}"
  STAGE_APP="${DIST_DIR}/${APP_NAME}"

  if [[ -n "${SIGN_ID}" || "${MAKE_DMG}" -eq 1 || "${INSTALL_APP}" -eq 1 ]]; then
    rm -rf "${STAGE_APP}"
    cp -R "${BUILT_APP}" "${STAGE_APP}"
    chmod -R u+w "${STAGE_APP}"
    xattr -cr "${STAGE_APP}"
  fi

  if [[ -n "${SIGN_ID}" ]]; then
    echo "==> Signing ${STAGE_APP} inside-out with '${SIGN_ID}'"
    FW_VER_DIR="$(find "${STAGE_APP}/Contents/Frameworks" -maxdepth 3 -type d -name "Versions" | head -n 1)"
    FW_ROOT="$(dirname "${FW_VER_DIR}")"
    FW_CUR="$(find "${FW_VER_DIR}" -mindepth 1 -maxdepth 1 -type d ! -name Current | head -n 1)"
    ENT_APP="${SRC_DIR}/chrome/app/app-entitlements.plist"
    ENT_REN="${SRC_DIR}/chrome/app/helper-renderer-entitlements.plist"
    ENT_GPU="${SRC_DIR}/chrome/app/helper-gpu-entitlements.plist"

    while IFS= read -r -d '' bin; do
      codesign --force --options runtime --timestamp --sign "${SIGN_ID}" "${bin}"
    done < <(find "${FW_CUR}/Libraries" "${FW_CUR}/Helpers" -maxdepth 1 -type f \( -name "*.dylib" -o -perm -111 \) -print0)

    for helper in "${FW_CUR}/Helpers"/*.app; do
      case "${helper}" in
        *"(GPU).app")
          codesign --force --options runtime --timestamp --entitlements "${ENT_GPU}" --sign "${SIGN_ID}" "${helper}"
          ;;
        *"(Renderer).app")
          codesign --force --options runtime --timestamp --entitlements "${ENT_REN}" --sign "${SIGN_ID}" "${helper}"
          ;;
        *)
          codesign --force --options runtime --timestamp --sign "${SIGN_ID}" "${helper}"
          ;;
      esac
    done

    codesign --force --options runtime --timestamp --sign "${SIGN_ID}" "${FW_ROOT}"
    codesign --force --options runtime --timestamp --entitlements "${ENT_APP}" --sign "${SIGN_ID}" "${STAGE_APP}"
    codesign --verify --deep --strict --verbose=2 "${STAGE_APP}"
  fi

  if [[ "${MAKE_DMG}" -eq 1 ]]; then
    DMG_OUT="${DIST_DIR}/Chromium-RTCI-macOS-$(uname -m).dmg"
    DMG_STAGE="$(mktemp -d /tmp/chromium-rtci-dmg-XXXXXX)"
    cp -R "${STAGE_APP}" "${DMG_STAGE}/"
    ln -s /Applications "${DMG_STAGE}/Applications"
    if [[ -f "${REPO_ROOT}/assets/app.icns" ]]; then
      cp "${REPO_ROOT}/assets/app.icns" "${DMG_STAGE}/.VolumeIcon.icns"
      SetFile -a C "${DMG_STAGE}" 2>/dev/null || true
    fi
    rm -f "${DMG_OUT}"
    hdiutil create -volname "Chromium RTCI" -srcfolder "${DMG_STAGE}" -ov -format UDZO -imagekey zlib-level=9 "${DMG_OUT}"
    rm -rf "${DMG_STAGE}"
    if [[ -n "${SIGN_ID}" ]]; then
      codesign --force --timestamp --sign "${SIGN_ID}" "${DMG_OUT}"
      codesign --verify --verbose=2 "${DMG_OUT}"
    fi
    shasum -a 256 "${DMG_OUT}"
    echo "    Packaged DMG: ${DMG_OUT}"
  fi

  if [[ "${INSTALL_APP}" -eq 1 ]]; then
    echo "==> Installing ${APP_NAME} to /Applications/"
    rm -rf "/Applications/${APP_NAME}"
    cp -R "${STAGE_APP}" "/Applications/${APP_NAME}"
  fi
fi

echo ""
echo "Done!"
if [[ "${RTCI_ONLY}" -eq 0 ]]; then
  echo "Run the apples-to-apples benchmark suite with:"
  echo "  deno run -A ${REPO_ROOT}/bench/run-bench.ts \\"
  echo "    --stock \"${SRC_DIR}/out/Stock/Content Shell.app/Contents/MacOS/Content Shell\" \\"
  echo "    --rtci  \"${SRC_DIR}/out/Rtci/Content Shell.app/Contents/MacOS/Content Shell\" --headed --sandbox"
fi
