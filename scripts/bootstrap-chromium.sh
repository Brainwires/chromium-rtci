#!/usr/bin/env bash
# Reproducible bootstrap script to build stock Chromium (`out/Stock`) and
# `chromium-rtci` (`out/Rtci`) side-by-side from a single Chromium checkout.
#
# Prerequisites:
#   - depot_tools on PATH (`fetch`, `gclient`, `gn`, `autoninja`)
#   - Rust toolchain (`cargo`, `rustc` >= 1.89)
#   - Sufficient disk space (~60 GB for Chromium checkout + dual builds)
#
# Usage:
#   ./scripts/bootstrap-chromium.sh [--checkout-dir ./chromium] [--jobs 8] [--skip-fetch]

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CHECKOUT_DIR="${REPO_ROOT}/chromium"
CARGO_JOBS="${CARGO_BUILD_JOBS:-1}"
NINJA_JOBS=""
SKIP_FETCH=0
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
    --content-shell-only)
      TARGETS=("content_shell")
      shift
      ;;
    -h|--help)
      sed -n '2,15p' "$0"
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

echo "==> [1/6] Building librtci_chromium_bridge.a (release, CARGO_BUILD_JOBS=${CARGO_JOBS})"
CARGO_BUILD_JOBS="${CARGO_JOBS}" cargo build \
  --manifest-path "${REPO_ROOT}/rtci-chromium-bridge/Cargo.toml" \
  --release --lib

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
    echo "==> [2/6] Fetching Chromium (shallow, --nohooks --no-history) into ${CHECKOUT_DIR}"
    mkdir -p "${CHECKOUT_DIR}"
    (
      cd "${CHECKOUT_DIR}"
      fetch --nohooks --no-history chromium
    )
  else
    echo "==> [2/6] Using existing Chromium checkout at ${CHECKOUT_DIR}/src"
  fi
  echo "==> Running gclient runhooks..."
  (
    cd "${CHECKOUT_DIR}/src"
    gclient runhooks
  )
else
  echo "==> [2/6] Skipping Chromium fetch (--skip-fetch)"
fi

SRC_DIR="${CHECKOUT_DIR}/src"
if [[ ! -d "${SRC_DIR}" ]]; then
  echo "ERROR: Chromium source tree not found at ${SRC_DIR}" >&2
  exit 1
fi

echo "==> [3/6] Overlaying //third_party/rtci into ${SRC_DIR}/third_party/rtci"
RTCI_DEST="${SRC_DIR}/third_party/rtci"
mkdir -p "${RTCI_DEST}/prebuilt"
cp "${REPO_ROOT}/gn/third_party/rtci/BUILD.gn" "${RTCI_DEST}/BUILD.gn"
cp "${REPO_ROOT}/gn/third_party/rtci/build_cargo_bridge.py" "${RTCI_DEST}/build_cargo_bridge.py"
chmod +x "${RTCI_DEST}/build_cargo_bridge.py"
rm -rf "${RTCI_DEST}/include" "${RTCI_DEST}/cpp"
cp -R "${REPO_ROOT}/rtci-chromium-bridge/include" "${RTCI_DEST}/include"
cp -R "${REPO_ROOT}/rtci-chromium-bridge/cpp" "${RTCI_DEST}/cpp"
cp "${BRIDGE_LIB}" "${RTCI_DEST}/prebuilt/librtci_chromium_bridge.a"

echo "==> [4/6] Applying patches from ${REPO_ROOT}/patches/*.patch (if present)"
shopt -s nullglob
PATCHES=("${REPO_ROOT}/patches"/*.patch)
if [[ ${#PATCHES[@]} -gt 0 ]]; then
  for p in "${PATCHES[@]}"; do
    echo "    Applying $(basename "${p}")"
    if git -C "${SRC_DIR}" apply --check "${p}" 2>/dev/null; then
      git -C "${SRC_DIR}" apply "${p}"
    else
      echo "    (already applied or skipped: $(basename "${p}"))"
    fi
  done
else
  echo "    No .patch files present yet; see patches/README.md and docs/chromium-seam.md."
fi
shopt -u nullglob

require_cmd gn
require_cmd autoninja

echo "==> [5/6] Configuring side-by-side GN out directories (out/Stock vs out/Rtci)"
mkdir -p "${SRC_DIR}/out/Stock" "${SRC_DIR}/out/Rtci"

cat > "${SRC_DIR}/out/Stock/args.gn" <<'EOF'
is_debug = false
is_component_build = false
symbol_level = 0
dcheck_always_on = false
use_rtci_webrtc = false
EOF

cat > "${SRC_DIR}/out/Rtci/args.gn" <<'EOF'
is_debug = false
is_component_build = false
symbol_level = 0
dcheck_always_on = false
use_rtci_webrtc = true
rtci_bridge_prebuilt_dir = "//third_party/rtci/prebuilt"
EOF

(
  cd "${SRC_DIR}"
  gn gen out/Stock
  gn gen out/Rtci
)

echo "==> [6/6] Building targets (${TARGETS[*]}) for out/Stock and out/Rtci"
NINJA_ARGS=()
if [[ -n "${NINJA_JOBS}" ]]; then
  NINJA_ARGS+=("-j" "${NINJA_JOBS}")
fi

(
  cd "${SRC_DIR}"
  autoninja "${NINJA_ARGS[@]}" -C out/Stock "${TARGETS[@]}"
  autoninja "${NINJA_ARGS[@]}" -C out/Rtci "${TARGETS[@]}"
)

echo ""
echo "Done! Run the apples-to-apples benchmark suite with:"
echo "  deno run -A ${REPO_ROOT}/bench/run-bench.ts \\"
echo "    --stock ${SRC_DIR}/out/Stock/content_shell \\"
echo "    --rtci  ${SRC_DIR}/out/Rtci/content_shell"
