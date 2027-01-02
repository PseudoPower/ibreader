#!/usr/bin/env bash
set -euo pipefail

# ---------------------------------------------------------------------------
# Real-Artifact 4-Way Provider ABI Matrix Verification (docs/architecture.md §7)
#
# Independently archives & builds:
#   - 5b51227 (pre-extension V1, 64 B host on 64-bit)
#   - f6c91c5 (extended-but-V1, 72 B host on 64-bit)
#   - HEAD    (current working tree V2, 80 B host on 64-bit)
# under ASan + UBSan without EVER recompiling old artifacts with new headers.
# ---------------------------------------------------------------------------

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
INKBOOK_DIR="$REPO_DIR/external/inkbook"
SAMPLE_BOOK="$REPO_DIR/tests/testdata/sample_book.ikb"

if [ ! -f "$INKBOOK_DIR/CMakeLists.txt" ]; then
    echo "ERROR: external/inkbook not initialized at $INKBOOK_DIR" >&2
    exit 1
fi
if [ ! -f "$SAMPLE_BOOK" ]; then
    echo "ERROR: sample_book.ikb not found at $SAMPLE_BOOK" >&2
    exit 1
fi

CC_BIN="${CC:-cc}"
WORK_DIR="$(mktemp -d /tmp/ibr_abi_matrix.XXXXXX)"
trap 'rm -rf "$WORK_DIR"' EXIT

echo "=== ibreader Real-Artifact 4-Way ABI Matrix (ASan + UBSan) ==="
echo "Repo: $REPO_DIR"
echo "Work: $WORK_DIR"
echo "CC:   $CC_BIN"

archive_and_build() {
    local name="$1"
    local commit="$2"
    local src_dir="$WORK_DIR/src_${name}"
    local bld_dir="$WORK_DIR/bld_${name}"

    if [ "$commit" = "WORKTREE" ]; then
        src_dir="$REPO_DIR"
    else
        mkdir -p "$src_dir"
        git -C "$REPO_DIR" archive "$commit" | tar -x -C "$src_dir"
    fi

    cmake -S "$src_dir" -B "$bld_dir" \
        -DIBR_SANITIZE=ON \
        -DIBR_BUILD_APPS=OFF \
        -DIBR_BUILD_TESTS=ON \
        -DIBREADER_INKBOOK_DIR="$INKBOOK_DIR" \
        >/dev/null
    cmake --build "$bld_dir" --target ibr_pal_posix ibr_mock_plugin -j4 >/dev/null

    local inc_flags=(
        "-I$src_dir/libs/ui/include"
        "-I$src_dir/libs/pal/include"
        "-I$src_dir/libs/reader/include"
        "-I$INKBOOK_DIR/libs/ikb/include"
    )
    if [ -d "$src_dir/libs/core/include" ]; then
        inc_flags+=("-I$src_dir/libs/core/include")
    fi
    local link_libs=(
        "$bld_dir/libibr_pal_posix.a"
        "$bld_dir/libibr_ui.a"
    )
    if [ -f "$bld_dir/libibr_core.a" ]; then
        link_libs+=("$bld_dir/libibr_core.a")
    fi
    link_libs+=(
        "$bld_dir/libreader.a"
        "$bld_dir/libreader_app_adapters.a"
        "$bld_dir/inkbook/libikb_port.a"
        "$bld_dir/inkbook/libikb.a"
    )
    local san_flags=(
        -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow
        -fsanitize=address,undefined -fno-omit-frame-pointer -g
    )

    # Compile independent host runner against THIS artifact's exact headers & libs
    "$CC_BIN" "${san_flags[@]}" "${inc_flags[@]}" \
        "$SCRIPT_DIR/abi_matrix_runner.c" \
        "${link_libs[@]}" \
        -pthread -lm -ldl \
        -o "$WORK_DIR/host_${name}"

    # Compile independent ABI spy plugin against THIS artifact's exact headers
    "$CC_BIN" "${san_flags[@]}" -fPIC -shared "${inc_flags[@]}" \
        "$SCRIPT_DIR/abi_spy_plugin.c" \
        -o "$WORK_DIR/spy_${name}.so"
}

echo ""
echo "[1/3] Building isolated historical & current artifacts with ASan + UBSan..."
archive_and_build "5b51227" "5b51227"
archive_and_build "f6c91c5" "f6c91c5"
archive_and_build "v2"      "WORKTREE"

MOCK_5B="$(find "$WORK_DIR/bld_5b51227" -maxdepth 2 -name "*ibr_mock_plugin.*" | head -n 1)"
MOCK_F6="$(find "$WORK_DIR/bld_f6c91c5" -maxdepth 2 -name "*ibr_mock_plugin.*" | head -n 1)"
MOCK_V2="$(find "$WORK_DIR/bld_v2"      -maxdepth 2 -name "*ibr_mock_plugin.*" | head -n 1)"

echo ""
echo "[2/3] Independent ABI Layout Probes:"
"$WORK_DIR/host_5b51227" probe "5b51227"
"$WORK_DIR/host_f6c91c5" probe "f6c91c5"
"$WORK_DIR/host_v2"      probe "HEAD(V2)"

echo ""
echo "[3/3] Running 4-Way Compatibility & Fail-Closed Rejection Matrix (ASan + UBSan):"

run_case() {
    local desc="$1"
    shift
    printf "  %-62s ... " "$desc"
    if "$@"; then
        echo "PASS"
    else
        echo "FAIL"
        exit 1
    fi
}

# 1. Old host + Same-gen Old plugin (Control)
run_case "1a. Old host (5b51227) + Old mock plugin (5b51227) [control]" \
    "$WORK_DIR/host_5b51227" accept "$SAMPLE_BOOK" "$MOCK_5B" 0
run_case "1b. Old host (f6c91c5) + Old mock plugin (f6c91c5) [control]" \
    "$WORK_DIR/host_f6c91c5" accept "$SAMPLE_BOOK" "$MOCK_F6" 0

# 2. Old host + New V2 plugin -> REJECTED pre-init (IKB_ERR_UNSUPPORTED, init=0)
run_case "2a. Old host (5b51227) + New V2 mock plugin -> REJECT pre-init" \
    "$WORK_DIR/host_5b51227" reject "$SAMPLE_BOOK" "$MOCK_V2"
run_case "2b. Old host (5b51227) + New V2 spy plugin  -> REJECT pre-init" \
    "$WORK_DIR/host_5b51227" reject "$SAMPLE_BOOK" "$WORK_DIR/spy_v2.so"
run_case "2c. Old host (f6c91c5) + New V2 mock plugin -> REJECT pre-init" \
    "$WORK_DIR/host_f6c91c5" reject "$SAMPLE_BOOK" "$MOCK_V2"
run_case "2d. Old host (f6c91c5) + New V2 spy plugin  -> REJECT pre-init" \
    "$WORK_DIR/host_f6c91c5" reject "$SAMPLE_BOOK" "$WORK_DIR/spy_v2.so"

# 3. New V2 host + Old V1 plugin (5b51227 64B & f6c91c5 72B) -> REJECTED pre-init,
#    zero leaks/handles, local_provider unaffected, V2 plugin loads cleanly afterward
run_case "3a. New V2 host + Old V1 mock (5b51227) -> REJECT + load V2" \
    "$WORK_DIR/host_v2" reject "$SAMPLE_BOOK" "$MOCK_5B" "$MOCK_V2"
run_case "3b. New V2 host + Old V1 spy  (5b51227) -> REJECT + load V2" \
    "$WORK_DIR/host_v2" reject "$SAMPLE_BOOK" "$WORK_DIR/spy_5b51227.so" "$MOCK_V2"
run_case "3c. New V2 host + Old V1 mock (f6c91c5) -> REJECT + load V2" \
    "$WORK_DIR/host_v2" reject "$SAMPLE_BOOK" "$MOCK_F6" "$MOCK_V2"
run_case "3d. New V2 host + Old V1 spy  (f6c91c5) -> REJECT + load V2" \
    "$WORK_DIR/host_v2" reject "$SAMPLE_BOOK" "$WORK_DIR/spy_f6c91c5.so" "$MOCK_V2"

# 4. New V2 host + New V2 plugin -> PASS (ready_at non-zero offset, stale drop, clean unload)
run_case "4.  New V2 host + New V2 mock plugin (ready_at + stale + P0-1)" \
    "$WORK_DIR/host_v2" accept "$SAMPLE_BOOK" "$MOCK_V2" 1

echo ""
echo "ALL 11 ABI MATRIX CASES PASSED UNDER ASan + UBSan!"
