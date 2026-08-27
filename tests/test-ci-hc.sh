#!/usr/bin/env bash
# tests/test-ci-hc.sh - build or run tests. Usage: ./test-ci-hc.sh -h
set -euo pipefail

# Paths relative to this script stay valid after we cd into --src-nginx.
TESTS_DIR="$(cd "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
MODULE_DIR="$TESTS_DIR/../module"
STAMP_NAME="BUILD_MODE"

ACTION=""
TARGET=""
BIN_DIR=""
NGX_SRC="${NGX_SRC:-}"
MODE_ARG=""
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 2)}"
STRESS_SEC="${STRESS_SEC:-30}"
NGINX_CONFIGURE_ARGS="${NGINX_CONFIGURE_ARGS:-}"

usage() {
    cat << 'EOF'
test-ci-hc.sh - build nginx+ngx_healthcheck, then run conformance or stress.

Usage:
  test-ci-hc.sh -h | --help

  test-ci-hc.sh build <MODE> --build-nginx DIR --src-nginx NGX_SRC [--jobs N] [--module DIR]
  test-ci-hc.sh run   <KIND> --build-nginx DIR [--mode MODE] [--stress-sec N] [--module DIR]

MODE (build / --mode):
  release            -O2 (no NGX_HEALTHCHECK_STRESS; conformance only)
  debug              -O0 -g3 --with-debug
  asan               ASan + UBSan   (aliases: asan+ubsan, asan-ubsan, ubsan)
  tsan               ThreadSanitizer (alias: thread)

KIND:
  conformance        ./test-run-hc.sh + ./test-*.conf + ./back-server.py
  stress             ./nginx.stress.conf as-is, then GET /hc-report
                     (debug / asan / tsan only; not release)

Layout relative to this script (nginx-module-healthcheck/tests):
  ../module/         sources, config
  ./                 test fixtures

--build-nginx DIR is the folder with nginx + ngx_*healthcheck_module.so (both actions).
Build writes DIR/BUILD_MODE; run reads it unless --mode is given.

Build:
  ./test-ci-hc.sh build release --build-nginx ../out/release --src-nginx ../nginx-1.31.3
  ./test-ci-hc.sh build debug   --build-nginx ../out/debug   --src-nginx ../nginx-1.31.3
  ./test-ci-hc.sh build asan    --build-nginx ../out/asan    --src-nginx ../nginx-1.31.3
  ./test-ci-hc.sh build tsan    --build-nginx ../out/tsan    --src-nginx ../nginx-1.31.3

Run. --mode needed only if DIR/BUILD_MODE is missing:
  ./test-ci-hc.sh run conformance --build-nginx ../out/release
  ./test-ci-hc.sh run conformance --build-nginx ../out/debug
  ./test-ci-hc.sh run stress      --build-nginx ../out/debug
  ./test-ci-hc.sh run conformance --build-nginx ../out/asan
  ./test-ci-hc.sh run stress      --build-nginx ../out/asan
  ./test-ci-hc.sh run conformance --build-nginx ../out/tsan
  ./test-ci-hc.sh run stress      --build-nginx ../out/tsan

Sanitizer runs (asan, tsan): ASan also checks leaks and stack-use-after-return.
After the run, only reports whose stack mentions ngx_healthcheck* are kept
and fail the job. ODR, nginx-core, and cycle-pool LSan on exit (ngx_palloc
from ngx_init_cycle / ngx_conf_parse, including HC directive arrays) are
counted and dropped. dump_nginx_crash runs only if the test process died.

Options:
  --build-nginx DIR directory with built nginx + .so (required)
  --src-nginx DIR   nginx source tree (build)
  --module DIR      module root (default: ../module)
  --mode MODE       build mode for run
  --jobs N, -j N    make -j (build)
  --stress-sec N    stress duration in seconds (default: 30)
  --configure-args  extra ./auto/configure flags (or env NGINX_CONFIGURE_ARGS)
EOF
    exit "${1:-0}"
}

die() { echo "ERROR: $*" >&2; exit 1; }

normalize_mode() {
    case "$1" in
        release|rel) echo release ;;
        debug|dbg)   echo debug ;;
        asan|asan+ubsan|asan-ubsan|ubsan) echo asan ;;
        tsan|thread) echo tsan ;;
        *) die "unknown build mode '$1' (release|debug|asan|tsan)" ;;
    esac
}

normalize_run() {
    case "$1" in
        conformance|conform|test|hc) echo conformance ;;
        stress|st)                   echo stress ;;
        *) die "unknown run kind '$1' (conformance|stress)" ;;
    esac
}

[[ $# -ge 1 ]] || usage 1
case "$1" in
    build|run) ACTION="$1"; shift ;;
    -h|--help) usage 0 ;;
    *) die "first argument must be 'build' or 'run'" ;;
esac

[[ $# -ge 1 ]] || die "$ACTION requires a mode/kind"
if [[ "$ACTION" = build ]]; then
    TARGET="$(normalize_mode "$1")"
else
    TARGET="$(normalize_run "$1")"
fi
shift

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-nginx) BIN_DIR="$2"; shift 2 ;;
        --src-nginx)   NGX_SRC="$2"; shift 2 ;;
        --module)     MODULE_DIR="$2"; shift 2 ;;
        --mode)       MODE_ARG="$(normalize_mode "$2")"; shift 2 ;;
        --jobs|-j)    JOBS="$2"; shift 2 ;;
        --stress-sec) STRESS_SEC="$2"; shift 2 ;;
        --configure-args) NGINX_CONFIGURE_ARGS="$2"; shift 2 ;;
        -h|--help)    usage 0 ;;
        *)            die "unknown option $1" ;;
    esac
done

[[ -n "$BIN_DIR" ]] || die "--build-nginx is required"
mkdir -p "$BIN_DIR"
BIN_DIR="$(cd "$BIN_DIR" && pwd)"
MODULE_DIR="$(cd "$MODULE_DIR" && pwd)" || die "module dir not found: $MODULE_DIR"
if [[ -n "$NGX_SRC" ]]; then
    NGX_SRC="$(cd "$NGX_SRC" && pwd)" || die "--src-nginx not found: $NGX_SRC"
fi

read_stamp() {
    if [[ -f "$BIN_DIR/$STAMP_NAME" ]]; then
        normalize_mode "$(tr -d '[:space:]' < "$BIN_DIR/$STAMP_NAME")"
    else
        echo ""
    fi
}

write_stamp() {
    printf '%s\n' "$1" > "$BIN_DIR/$STAMP_NAME"
}

resolve_run_mode() {
    local stamped
    stamped="$(read_stamp)"
    if [[ -n "$MODE_ARG" && -n "$stamped" && "$MODE_ARG" != "$stamped" ]]; then
        die "--mode $MODE_ARG does not match $BIN_DIR/$STAMP_NAME ($stamped)"
    fi
    if [[ -n "$MODE_ARG" ]]; then
        echo "$MODE_ARG"
        return
    fi
    [[ -n "$stamped" ]] || die "build mode unknown: pass --mode or build into --build-nginx first"
    echo "$stamped"
}

# GCC 10+: static analyzer. Clang defines __GNUC__ too — skip it.
gcc_analyzer_opt() {
    local cc="${CC:-cc}"
    if echo | "$cc" -E -dM - 2>/dev/null | grep -q '__clang__'; then
        echo ""
        return
    fi
    if echo | "$cc" -E -dM - 2>/dev/null | grep -q '__GNUC__'; then
        echo "-fanalyzer"
        return
    fi
    echo ""
}

cc_opt_for() {
    case "$1" in
        release) echo "-O2" ;;
        debug)   echo "-O0 -g3 -fno-omit-frame-pointer -DNGX_HEALTHCHECK_STRESS=1" ;;
        asan)    echo "-O1 -g -fno-omit-frame-pointer -DNGX_HEALTHCHECK_STRESS=1 -fsanitize=address,undefined" ;;
        tsan)    echo "-O1 -g -fno-omit-frame-pointer -DNGX_HEALTHCHECK_STRESS=1 -fsanitize=thread" ;;
    esac
}

# -fanalyzer on ngx_healthcheck *.o only. Putting it in --with-cc-opt
# analyzes the whole nginx tree and dumps core-file noise.
inject_module_analyzer() {
    local mf="$1"
    local an
    an="$(gcc_analyzer_opt)"
    [[ -n "$an" ]] || return 0
    [[ -f "$mf" ]] || die "no $mf after configure"
    {
        printf '\n# -fanalyzer: ngx_healthcheck translation units only (not nginx core)\n'
        printf '%%ngx_healthcheck_conf.o %%ngx_healthcheck_module.o %%ngx_healthcheck_shm.o %%ngx_healthcheck_requests.o %%ngx_healthcheck_report.o: CFLAGS += %s\n' "$an"
    } >> "$mf"
    echo "==> analyzer $an on ngx_healthcheck_*.o" >&2
}

ld_opt_for() {
    case "$1" in
        asan) echo "-fsanitize=address,undefined" ;;
        tsan) echo "-fsanitize=thread" ;;
        *)    echo "" ;;
    esac
}

# TSan + ASLR: "unexpected memory mapping". setarch -R is often denied
# in containers. Probe first; never let a failed setarch abort the build.
MMAP_RND_SAVED=""
ASLR_SAVED=""

restore_tsan_aslr() {
    if [[ -n "${MMAP_RND_SAVED:-}" && -w /proc/sys/vm/mmap_rnd_bits ]]; then
        printf '%s\n' "$MMAP_RND_SAVED" >/proc/sys/vm/mmap_rnd_bits || true
        MMAP_RND_SAVED=""
    fi
    if [[ -n "${ASLR_SAVED:-}" && -w /proc/sys/kernel/randomize_va_space ]]; then
        printf '%s\n' "$ASLR_SAVED" >/proc/sys/kernel/randomize_va_space || true
        ASLR_SAVED=""
    fi
}

# Ubuntu/new kernels use mmap_rnd_bits=32; TSan needs <=28. personality() is denied.
relax_tsan_aslr() {
    if [[ -w /proc/sys/vm/mmap_rnd_bits ]]; then
        MMAP_RND_SAVED=$(tr -d '\n' </proc/sys/vm/mmap_rnd_bits || true)
        printf '28\n' >/proc/sys/vm/mmap_rnd_bits || true
        echo "==> tsan mmap_rnd_bits $MMAP_RND_SAVED -> $(tr -d '\n' </proc/sys/vm/mmap_rnd_bits)" >&2
    fi
    if [[ -w /proc/sys/kernel/randomize_va_space ]]; then
        ASLR_SAVED=$(tr -d '\n' </proc/sys/kernel/randomize_va_space || true)
        printf '0\n' >/proc/sys/kernel/randomize_va_space || true
        echo "==> tsan randomize_va_space $ASLR_SAVED -> $(tr -d '\n' </proc/sys/kernel/randomize_va_space)" >&2
    fi
}

with_aslr_off() {
    if command -v setarch >/dev/null 2>&1 \
       && setarch "$(uname -m)" -R true >/dev/null 2>&1; then
        setarch "$(uname -m)" -R "$@"
    else
        "$@"
    fi
}

run_env_for() {
    # halt_on_error=0 / abort_on_error=0: finish the suite, then keep only
    # real module reports. nginx-core and cycle-pool exit leaks are noise.
    local log="$BIN_DIR/san"
    case "$1" in
        asan)
            echo "ASAN_OPTIONS=detect_leaks=1:detect_odr_violation=0:abort_on_error=0:halt_on_error=0:handle_segv=1:detect_stack_use_after_return=1:strict_string_checks=1:log_path=${log}.asan"
            echo "UBSAN_OPTIONS=halt_on_error=0:print_stacktrace=1:log_path=${log}.ubsan"
            ;;
        tsan)
            echo "TSAN_OPTIONS=halt_on_error=0:report_thread_leaks=0:die_after_fork=0:log_path=${log}.tsan"
            ;;
    esac
}

# Extra sanitizer files written via log_path= (asan.asan.<pid>, ...).
sanitizer_log_globs() {
    shopt -s nullglob
    local f
    for f in "$BIN_DIR"/san.asan.* "$BIN_DIR"/san.ubsan.* "$BIN_DIR"/san.tsan.*; do
        printf '%s\n' "$f"
    done
    shopt -u nullglob
}

# Keep reports that mention this module in any stack frame.
# Drop ODR (dynamic ngx_modules), nginx-core, and cycle-pool LSan on exit.
# nginx does not free cycle->pool on SIGTERM; LSan then lists every
# ngx_palloc from conf parse (including HC match/health_check arrays).
# Prints kept reports to stderr. Returns 2 if any real module report was found.
review_sanitizer_logs() {
    local mode="$1"
    shift
    case "$mode" in asan|tsan) ;; *) return 0 ;; esac

    local tmp="$BIN_DIR/.sanitizer-input.log"
    : > "$tmp"
    local f
    for f in "$@" $(sanitizer_log_globs); do
        [[ -f "$f" ]] && cat "$f" >> "$tmp"
    done
    [[ -s "$tmp" ]] || return 0

    python3 - "$tmp" << 'PY'
import re, sys
path = sys.argv[1]
text = open(path, errors="replace").read()
mod = re.compile(
    r"ngx_(?:http_|stream_)?healthcheck"
    r"|ngx_healthcheck_[A-Za-z0-9_]+"
    r"|ngx_healthcheck_[A-Za-z0-9_]+\.c",
    re.I,
)
start = re.compile(
    r"^=+$"
    r"|ERROR:\s*(Address|Leak|UndefinedBehavior)Sanitizer"
    r"|WARNING:\s*ThreadSanitizer"
    r"|SUMMARY:\s*(Address|Leak|Thread|UndefinedBehavior)Sanitizer"
    r"|runtime error:",
    re.I,
)
leak_item = re.compile(r"^(?:Direct|Indirect)\s+leak\s+of\s+", re.I)
pool_alloc = re.compile(
    r"ngx_palloc|ngx_pcalloc|ngx_pnalloc|ngx_palloc_small|ngx_palloc_large"
    r"|ngx_palloc_block|ngx_create_pool|ngx_array_init|ngx_array_push"
    r"|ngx_array_create|ngx_memalign|ngx_alloc\b",
    re.I,
)
cycle = re.compile(
    r"ngx_init_cycle|ngx_conf_parse|ngx_conf_handler|ngx_conf_read_token"
    r"|ngx_http_block|ngx_stream_block",
    re.I,
)
odr = re.compile(r"odr-violation", re.I)
lsan_hdr = re.compile(r"LeakSanitizer", re.I)

blocks, cur = [], []
for line in text.splitlines(True):
    if start.search(line) and cur:
        blocks.append("".join(cur))
        cur = [line]
    else:
        cur.append(line)
if cur:
    blocks.append("".join(cur))
if not blocks:
    blocks = [text]

items = []
for b in blocks:
    if lsan_hdr.search(b) or leak_item.search(b):
        parts, buf = [], []
        for line in b.splitlines(True):
            if leak_item.match(line) and buf:
                parts.append("".join(buf))
                buf = [line]
            else:
                buf.append(line)
        if buf:
            parts.append("".join(buf))
        leaks = [p for p in parts if leak_item.search(p)]
        items.extend(leaks if leaks else [b])
    else:
        items.append(b)

kept, n_odr, n_core, n_pool = [], 0, 0, 0
for b in items:
    if odr.search(b):
        n_odr += 1
        continue
    is_leak = bool(leak_item.search(b) or lsan_hdr.search(b))
    if is_leak and pool_alloc.search(b) and cycle.search(b):
        n_pool += 1
        continue
    if mod.search(b):
        kept.append(b)
    else:
        n_core += 1
ignored = n_odr + n_core + n_pool
if ignored:
    print(
        f"==> sanitizer: ignored {ignored} report(s) "
        f"(odr={n_odr}, nginx-core={n_core}, cycle-pool={n_pool})",
        file=sys.stderr,
    )
if kept:
    print("==> sanitizer: reports in ngx_healthcheck", file=sys.stderr)
    sys.stderr.write("".join(kept))
    if not kept[-1].endswith("\n"):
        sys.stderr.write("\n")
    sys.exit(2)
sys.exit(0)
PY
}

CORE_PATTERN_FILE="/proc/sys/kernel/core_pattern"
CORE_PATTERN_SAVED=""

restore_core_pattern() {
    restore_tsan_aslr
    if [[ -n "${CORE_PATTERN_SAVED:-}" && -w "$CORE_PATTERN_FILE" ]]; then
        printf '%s\n' "$CORE_PATTERN_SAVED" > "$CORE_PATTERN_FILE" || true
        CORE_PATTERN_SAVED=""
    fi
}

enable_coredumps() {
    ulimit -c unlimited 2>/dev/null || true
    if [[ -w "$CORE_PATTERN_FILE" ]]; then
        CORE_PATTERN_SAVED=$(tr -d '\n' < "$CORE_PATTERN_FILE" || true)
        printf '%s\n' "$BIN_DIR/core.%p" > "$CORE_PATTERN_FILE" || true
        local now
        now=$(tr -d '\n' < "$CORE_PATTERN_FILE" || true)
        echo "==> core_pattern now=$now" >&2
        if [[ "$now" == "|"* ]]; then
            echo "==> cannot override systemd core_pattern; stacks via gdb" >&2
        fi
    fi
    trap restore_core_pattern EXIT
}

# Run nginx under gdb so a SIGSEGV prints a stack even without a core file.
gdb_run() {
    local log="$1"
    shift
    if ! command -v gdb >/dev/null 2>&1; then
        echo "ERROR: gdb not in PATH, cannot print call stack" >&2
        "$@" >"$log" 2>&1
        return $?
    fi
    gdb --return-child-result -batch -nx \
        -ex "set pagination off" \
        -ex "set confirm off" \
        -ex "set print thread-events off" \
        -ex "run" \
        -ex "printf \"\\n==== BACKTRACE ====\\n\"" \
        -ex "thread apply all bt" \
        -ex "bt full" \
        --args "$@" >"$log" 2>&1
}

# Print thread backtraces from a core next to nginx. Uses gdb, else lldb.
print_core_stack() {
    local bin="$1"
    local core="$2"

    echo "==> core $core" >&2
    file "$core" >&2 || true
    if command -v gdb >/dev/null 2>&1; then
        gdb -batch -nx \
            -ex "set pagination off" \
            -ex "set print thread-events off" \
            -ex "thread apply all bt" \
            -ex "bt full" \
            "$bin" "$core" >&2 || true
        return
    fi
    if command -v lldb >/dev/null 2>&1; then
        lldb --batch \
            -o "thread backtrace all" \
            -o "bt all" \
            -- "$bin" -c "$core" >&2 || true
        return
    fi
    echo "    install gdb (or lldb) to print the stack; core kept" >&2
}

# After a crash: pick the newest core for this binary and print the stack.
dump_nginx_crash() {
    local bin="${1:-$BIN_DIR/nginx}"
    local note="${2:-}"
    local core out pattern
    local -a found=()

    echo "==> nginx crash${note:+: $note}" >&2
    if [[ -r /proc/sys/kernel/core_pattern ]]; then
        pattern=$(tr -d '\n' </proc/sys/kernel/core_pattern)
        echo "    core_pattern=$pattern" >&2
    fi

    sleep 1

    shopt -s nullglob
    found+=(
        "$BIN_DIR"/core
        "$BIN_DIR"/core.*
        "$BIN_DIR"/nginx.core
        "$PWD"/core
        "$PWD"/core.*
    )
    shopt -u nullglob

    if command -v coredumpctl >/dev/null 2>&1; then
        out="$BIN_DIR/core.from-systemd"
        rm -f "$out"
        coredumpctl dump -1 -o "$out" >/dev/null 2>&1 || \
            coredumpctl dump "$bin" -o "$out" >/dev/null 2>&1 || true
        [[ -s "$out" ]] && found+=("$out")
        coredumpctl info -1 >&2 2>/dev/null || true
    fi

    core=""
    local f
    for f in "${found[@]}"; do
        [[ -f "$f" && -s "$f" ]] || continue
        if [[ -z "$core" || "$f" -nt "$core" ]]; then
            core="$f"
        fi
    done

    if [[ -z "$core" ]]; then
        echo "    no core file (ulimit -c, core_pattern, or cwd=$BIN_DIR)" >&2
        return 0
    fi
    print_core_stack "$bin" "$core"
}

apply_run_env() {
    local line
    rm -f "$BIN_DIR"/san.asan.* "$BIN_DIR"/san.ubsan.* "$BIN_DIR"/san.tsan.* \
          "$BIN_DIR"/.sanitizer-input.log 2>/dev/null || true
    while IFS= read -r line; do
        [[ -z "$line" ]] && continue
        export "$line"
    done < <(run_env_for "$1")
    [[ "$1" = tsan ]] && relax_tsan_aslr
    if [[ "$1" = tsan && -x "$BIN_DIR/nginx" ]]; then
        local pf
        pf=$(mktemp)
        if ! "$BIN_DIR/nginx" -v >"$pf" 2>&1; then
            if grep -q "unexpected memory mapping" "$pf"; then
                cat "$pf" >&2
                rm -f "$pf"
                die "TSan cannot start here (ASLR). mmap_rnd_bits=$(cat /proc/sys/vm/mmap_rnd_bits 2>/dev/null || echo n/a) randomize_va_space=$(cat /proc/sys/kernel/randomize_va_space 2>/dev/null || echo n/a). Need a privileged host/container: sysctl vm.mmap_rnd_bits=28 and/or kernel.randomize_va_space=0 (setarch -R is denied in this box)."
            fi
        fi
        rm -f "$pf"
    fi
}

do_build() {
    local mode="$1"
    local builddir="$BIN_DIR/.build"
    local cc_opt ld_opt extra=()

    [[ -n "$NGX_SRC" ]] || die "build requires --src-nginx <nginx-source>"
    [[ -f "$NGX_SRC/src/core/nginx.h" ]] || die "$NGX_SRC is not an nginx source tree"
    [[ -f "$NGX_SRC/auto/configure" ]] || die "no $NGX_SRC/auto/configure"
    [[ -f "$MODULE_DIR/config" ]] || die "no $MODULE_DIR/config"

    [[ "$mode" = tsan ]] && relax_tsan_aslr

    cc_opt="$(cc_opt_for "$mode")"
    ld_opt="$(ld_opt_for "$mode")"
    # configure runs conftest binaries; TSan FATAL there under ASLR.
    local cc_cfg="$cc_opt" ld_cfg="$ld_opt"
    if [[ "$mode" = tsan ]]; then
        cc_cfg="${cc_opt//-fsanitize=thread/}"
        ld_cfg="${ld_opt//-fsanitize=thread/}"
    fi

    echo "==> BUILD mode=$mode"
    echo "    src     $NGX_SRC"
    echo "    module  $MODULE_DIR"
    echo "    tests   $TESTS_DIR"
    echo "    dir     $BIN_DIR"
    echo "    cc-opt  $cc_opt"
    echo "    ld-opt  $ld_opt"

    rm -rf "$builddir"
    mkdir -p "$builddir"

    extra=(--builddir="$builddir" --with-cc-opt="$cc_cfg")
    [[ -n "$ld_cfg" ]] && extra+=(--with-ld-opt="$ld_cfg")
    extra+=(--with-http_ssl_module --with-stream --with-stream_ssl_module)
    extra+=(--add-dynamic-module="$MODULE_DIR")
    [[ "$mode" = debug ]] && extra+=(--with-debug)
    if [[ -n "$NGINX_CONFIGURE_ARGS" ]]; then
        # shellcheck disable=SC2206
        extra+=($NGINX_CONFIGURE_ARGS)
        echo "    extra-cfg $NGINX_CONFIGURE_ARGS"
    fi

    (
        cd "$NGX_SRC"
        if [[ -f Makefile ]]; then
            make -f Makefile clean >/dev/null 2>&1 || true
        fi
        ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0:detect_odr_violation=0:abort_on_error=0}" \
        UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=0}" \
        TSAN_OPTIONS="${TSAN_OPTIONS:-report_thread_leaks=0:die_after_fork=0}" \
        with_aslr_off ./auto/configure "${extra[@]}"
        if [[ "$mode" = tsan ]]; then
            local mf="$builddir/Makefile"
            [[ -f "$mf" ]] || die "no $mf after configure"
            {
                printf '\n# tsan injected after configure (conftest must not link TSan)\n'
                printf 'CFLAGS += -fsanitize=thread -fPIC\n'
                printf 'LINK += -fsanitize=thread\n'
                printf 'CFLAGS := $(filter-out -pie -fPIE -fpie,$(CFLAGS))\n'
                printf 'LINK := $(filter-out -pie -fPIE -fpie,$(LINK))\n'
                printf '%s: LINK += -no-pie\n' "$builddir/nginx"
            } >> "$mf"
        fi
        if [[ "$mode" != release ]]; then
            inject_module_analyzer "$builddir/Makefile"
        fi
        with_aslr_off make -j"$JOBS"
    )

    cp -f "$builddir/ngx_http_healthcheck_module.so" "$BIN_DIR/"
    cp -f "$builddir/ngx_stream_healthcheck_module.so" "$BIN_DIR/"
    if [[ "$mode" = tsan ]] && command -v setarch >/dev/null 2>&1 \
       && setarch "$(uname -m)" -R true >/dev/null 2>&1; then
        cp -f "$builddir/nginx" "$BIN_DIR/nginx.bin"
        chmod +x "$BIN_DIR/nginx.bin"
        cat > "$BIN_DIR/nginx" << 'WRAP'
#!/bin/bash
here=$(dirname -- "$(readlink -f -- "$0")")
exec setarch "$(uname -m)" -R "$here/nginx.bin" "$@"
WRAP
        chmod +x "$BIN_DIR/nginx"
        echo "==> tsan wrapper $BIN_DIR/nginx -> setarch -R nginx.bin"
    else
        cp -f "$builddir/nginx" "$BIN_DIR/nginx"
        chmod +x "$BIN_DIR/nginx"
    fi
    write_stamp "$mode"
    echo "==> installed $BIN_DIR/nginx  (BUILD_MODE=$mode)"
    if command -v file >/dev/null 2>&1; then
        file "$BIN_DIR/nginx" || true
    fi
    restore_tsan_aslr
}

do_conformance() {
    local mode="$1"
    local wait=5
    local runner="$TESTS_DIR/test-run-hc.sh"

    [[ -f "$BIN_DIR/nginx" ]] || die "no $BIN_DIR/nginx"
    [[ -f "$runner" ]] || die "no $runner"
    [[ -f "$TESTS_DIR/test-nginx-hc.conf" ]] || die "no $TESTS_DIR/test-nginx-hc.conf"
    [[ -f "$TESTS_DIR/test-back-server-hc.conf" ]] || die "no $TESTS_DIR/test-back-server-hc.conf"

    case "$mode" in asan|tsan) wait=12 ;; esac

    apply_run_env "$mode"
    enable_coredumps
    echo "==> CONFORMANCE mode=$mode dir=$BIN_DIR WAIT_SEC=$wait"
    chmod +x "$runner" 2>/dev/null || true
    local sanlog="$BIN_DIR/test-conformance.sanitizer.log"
    local rc=0
    local runner_rc=0
    set +e
    WAIT_SEC="$wait" \
    NGINX_BIN="$BIN_DIR/nginx" \
    NGINX_PREFIX="$BIN_DIR" \
    "$runner" 2>"$sanlog"
    runner_rc=$?
    rc=$runner_rc
    set -e
    case "$mode" in
        asan|tsan)
            review_sanitizer_logs "$mode" "$sanlog" \
                "$BIN_DIR/test-nginx-error.log" \
                "$BIN_DIR/logs/error.log" \
                || rc=2
            ;;
        *)
            [[ -s "$sanlog" ]] && cat "$sanlog" >&2
            ;;
    esac
    if [[ "$runner_rc" -ne 0 ]]; then
        dump_nginx_crash "$BIN_DIR/nginx" "conformance"
        exit "$runner_rc"
    fi
    [[ "$rc" -eq 0 ]] || exit "$rc"
}

do_stress() {
    local mode="$1"
    local conf="$TESTS_DIR/nginx.stress.conf"
    local err_log="$BIN_DIR/test-stress-extreme-error.log"
    local pid_file="$BIN_DIR/test-stress-extreme.pid"
    local nginx="$BIN_DIR/nginx"
    local pid i report rc=0

    [[ -f "$nginx" ]] || die "no $nginx"
    [[ -f "$conf" ]] || die "no $conf"

    apply_run_env "$mode"
    enable_coredumps
    echo "==> STRESS mode=$mode dir=$BIN_DIR sec=$STRESS_SEC"
    echo "    conf $conf"

    mkdir -p "$BIN_DIR/logs"
    : > "$err_log"
    rm -f "$pid_file"

    local sanlog="$BIN_DIR/test-stress.sanitizer.log"
    local tlog="$BIN_DIR/test-stress-t.log"
    : > "$sanlog"
    : > "$tlog"

    dump_stress_logs() {
        echo "----- $tlog -----" >&2
        cat "$tlog" >&2 || true
        echo "----- $err_log -----" >&2
        cat "$err_log" >&2 || true
        echo "----- $sanlog -----" >&2
        cat "$sanlog" >&2 || true
    }

    local trc=0
    set +e
    ( cd "$BIN_DIR" && "$nginx" -t -e "$err_log" -p "$BIN_DIR" -c "$conf" >"$tlog" 2>&1 )
    trc=$?
    set -e
    if [[ "$trc" -ne 0 ]]; then
        echo "ERROR: nginx -t failed for stress config (rc=$trc)" >&2
        dump_stress_logs
        if [[ "$trc" -ge 128 ]]; then
            echo "----- gdb / nginx -t -----" >&2
            gdb_run "$tlog" "$nginx" -t -e "$err_log" -p "$BIN_DIR" -c "$conf" || true
            cat "$tlog" >&2 || true
            dump_nginx_crash "$nginx" "nginx -t signal $((trc - 128))"
        fi
        restore_core_pattern
        exit 1
    fi

    # cwd = BIN_DIR so a default "core" pattern lands next to the binary.
    (
        cd "$BIN_DIR"
        "$nginx" -e "$err_log" -p "$BIN_DIR" -c "$conf" >>"$sanlog" 2>&1
    ) &
    pid=$!
    local waited=0
    while [[ "$waited" -lt 5 ]]; do
        if [[ -f "$pid_file" ]] && kill -0 "$pid" 2>/dev/null; then
            break
        fi
        if ! kill -0 "$pid" 2>/dev/null; then
            echo "ERROR: stress nginx failed to start" >&2
            dump_stress_logs
            dump_nginx_crash "$nginx" "start"
            exit 1
        fi
        sleep 1
        waited=$((waited + 1))
    done
    if ! kill -0 "$pid" 2>/dev/null; then
        echo "ERROR: stress nginx failed to start" >&2
        dump_stress_logs
        dump_nginx_crash "$nginx" "start"
        exit 1
    fi

    cleanup_stress() {
        if kill -0 "$pid" 2>/dev/null; then
            kill "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
        fi
        if [[ -f "$pid_file" ]]; then
            local p
            p=$(cat "$pid_file" 2>/dev/null || true)
            if [[ -n "$p" ]] && kill -0 "$p" 2>/dev/null; then
                kill "$p" 2>/dev/null || true
                wait "$p" 2>/dev/null || true
            fi
            rm -f "$pid_file"
        fi
        restore_core_pattern
    }
    trap cleanup_stress EXIT

    for i in $(seq 1 "$STRESS_SEC"); do
        if ! kill -0 "$pid" 2>/dev/null; then
            echo "ERROR: nginx died at ${i}s" >&2
            tail -40 "$err_log" >&2 || true
            dump_nginx_crash "$nginx" "died at ${i}s"
            rc=1
            break
        fi
        if grep -E -q 'worker process [0-9]+ exited (on signal|with code)|SIGSEGV|SIGABRT|core dumped' \
                "$err_log" 2>/dev/null; then
            echo "ERROR: worker crash" >&2
            grep -E 'worker process|SIGSEGV|SIGABRT|core dumped' "$err_log" >&2 || true
            dump_nginx_crash "$nginx" "worker"
            rc=1
            break
        fi
        sleep 1
    done

    if [[ "$rc" = 0 ]]; then
        report="$(curl -sS --max-time 3 http://127.0.0.1:18080/hc-report || true)"
        echo "$report"
        if ! echo "$report" | grep -q 'peers='; then
            echo "ERROR: /hc-report has no peers=" >&2
            rc=1
        fi
    fi

    trap - EXIT
    cleanup_stress
    restore_core_pattern
    case "$mode" in
        asan|tsan)
            review_sanitizer_logs "$mode" "$sanlog" "$err_log" || rc=2
            ;;
        *)
            [[ -s "$sanlog" ]] && cat "$sanlog" >&2
            ;;
    esac
    [[ "$rc" = 0 ]] || exit "$rc"
    echo "==> STRESS ok"
}

case "$ACTION" in
    build)
        do_build "$TARGET"
        ;;
    run)
        MODE="$(resolve_run_mode)"
        echo "==> RUN kind=$TARGET mode=$MODE dir=$BIN_DIR"
        case "$TARGET" in
            conformance) do_conformance "$MODE" ;;
            stress)
                if [[ "$MODE" = release ]]; then
                    die "stress is not available in release (no NGX_HEALTHCHECK_STRESS)"
                fi
                do_stress "$MODE"
                ;;
        esac
        ;;
esac
