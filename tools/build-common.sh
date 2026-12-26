# Shared by build_release.sh, build_debug.sh and build_re.sh (sourced, not run).
#
# Reruns keep build/ and the dependency sources in .cmake-deps/, so they only rebuild what changed.
# build/ is configured from scratch when the settings differ from its last configure (build type,
# backend, YATAIDON_* variables, .env) or with --clean; --clean-deps also downloads every dependency
# again.

yd_clean=0
yd_clean_deps=0
yd_backend=raylib

# yd_parse_args "<accepted flags>" "$@"
yd_parse_args() {
    local allowed="$1" arg
    shift
    for arg in "$@"; do
        case " $allowed " in
            *" $arg "*) ;;
            *) echo "Unknown option: $arg (accepted: $allowed)" >&2; exit 2 ;;
        esac
        case "$arg" in
            --bgfx) yd_backend=bgfx ;;
            --clean) yd_clean=1 ;;
            --clean-deps) yd_clean=1; yd_clean_deps=1 ;;
        esac
    done
}

# Cores, for splitting the skin checksums
yd_jobs() {
    getconf _NPROCESSORS_ONLN 2>/dev/null || nproc 2>/dev/null || echo 2
}

# yd_configure <build type> [cmake args...]
yd_configure() {
    local type="$1"
    shift
    local args=(-S . -B build -G Ninja -DCMAKE_BUILD_TYPE="$type" "$@")
    if command -v ccache >/dev/null 2>&1; then
        args+=(-DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
    fi
    # Every dependency is pinned, so a populated .cmake-deps/ never needs the network again.
    args+=(-DFETCHCONTENT_UPDATES_DISCONNECTED=ON)

    # CMake reads .env only when it creates the cache, so a changed .env needs a fresh build/.
    local settings="${args[*]}"
    [ -f .env ] && settings="$settings env:$(cksum < .env)"
    local stamp=build/.yataidon-configure

    if [ "$yd_clean_deps" = 1 ]; then
        echo "Removing build/ and .cmake-deps/..."
        rm -rf build .cmake-deps
    elif [ "$yd_clean" = 1 ]; then
        echo "Removing build/ (keeping the downloads in .cmake-deps/)..."
        rm -rf build
    elif [ -e build ] && [ "$(cat "$stamp" 2>/dev/null)" != "$settings" ]; then
        echo "Build settings changed: configuring a fresh build/ (keeping the downloads in .cmake-deps/)..."
        rm -rf build
    fi

    # A sub-build made by another generator (an IDE, a Makefiles preset) stops configure with
    # "generator does not match"; remove just those.
    local cache
    for cache in .cmake-deps/*-subbuild/CMakeCache.txt; do
        [ -f "$cache" ] || continue
        grep -q '^CMAKE_GENERATOR:INTERNAL=Ninja$' "$cache" || rm -rf "$(dirname "$cache")"
    done

    if [ -f build/build.ninja ] && [ -f "$stamp" ]; then
        echo "build/ is configured with these settings already; skipping configure (--clean starts over)."
        return 0
    fi
    cmake "${args[@]}"
    printf '%s' "$settings" > "$stamp"
}

yd_build() {
    cmake --build build --parallel
}

yd_copy_binary() {
    if [ -f build/bin/YataiDON ]; then
        echo ""
        echo "Copying executable to root directory..."
        cp build/bin/YataiDON ./YataiDON
        chmod +x ./YataiDON
        echo "Build complete! Executable is ready at ./YataiDON"
    else
        echo "Error: Executable not found at build/bin/YataiDON"
        exit 1
    fi
}

# Per-skin checksums (used by the updater for individual file updates). The files of a skin are
# hashed in parallel chunks joined in the original order, so the output is the same as one
# sequential sha256sum. A skin is skipped when its checksums.sha256 is still the one written here
# last time (copy in build/.skin-checksums/) and no file was added, removed or written since.
yd_skin_checksums() {
    echo ""
    echo "Generating skin checksums..."
    local jobs root path
    jobs=$(yd_jobs)
    root=$(pwd)
    mkdir -p build/.skin-checksums
    for path in Skins/*/; do
        path=${path%/}
        [ -d "$path" ] || continue
        (
            last="$root/build/.skin-checksums/$(basename "$path")"
            cd "$path" || exit 1
            tmp=$(mktemp -d "${TMPDIR:-/tmp}/yd-skinsum.XXXXXX") || exit 1
            trap 'rm -rf "$tmp"' EXIT
            find . -type f -not -path './.git/*' -not -name '.git' -not -name 'checksums.sha256' | sort > "$tmp/list"
            if [ -f checksums.sha256 ] && cmp -s checksums.sha256 "$last" &&
                sed 's/^[0-9a-f]* \*//' checksums.sha256 | cmp -s - "$tmp/list" &&
                [ -z "$(find . -type f -not -path './.git/*' -not -name '.git' -not -name 'checksums.sha256' \
                    \( -newer checksums.sha256 -o -cnewer checksums.sha256 \) -print | head -1)" ]; then
                echo "  $path/checksums.sha256 up to date"
                exit 0
            fi
            # The updater of version 1.1.2 and older splits the lines of checksums.sha256 at spaces.
            if LC_ALL=C grep '[[:space:]]' "$tmp/list" >&2; then
                echo "Error: these file names in $path contain spaces, which older updaters cannot read" >&2
                exit 1
            fi
            if [ -s "$tmp/list" ]; then
                split -l $(( $(wc -l < "$tmp/list") / jobs + 1 )) "$tmp/list" "$tmp/part."
                pids=()
                for part in "$tmp"/part.*; do
                    tr '\n' '\0' < "$part" | xargs -0 sha256sum --binary > "$part.sum" &
                    pids+=($!)
                done
                failed=0
                for pid in "${pids[@]}"; do wait "$pid" || failed=1; done
                cat "$tmp"/part.*.sum > checksums.sha256
                [ "$failed" = 0 ] || exit 1
            else
                xargs sha256sum --binary < "$tmp/list" > checksums.sha256
            fi
            cp checksums.sha256 "$last"
            echo "  $path/checksums.sha256 written"
        )
    done
}
