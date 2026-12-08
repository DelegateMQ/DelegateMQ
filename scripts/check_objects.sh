#!/usr/bin/env bash
# Module: check_objects.sh
# Description:
#   Checks compiled embedded object files for symbols the library rules ban
#   (CLAUDE.md, skill dmq-library). A source grep can miss these when they come in through a
#   template or an indirect include; the object file can't hide them.
#
#   - __atomic_*          libatomic call (atomic RMW on Cortex-M0, or a 64-bit
#                         std::atomic): arm-none-eabi has no libatomic, so it won't link
#   - __cxa_guard_*       guarded function-local static: hangs in an ISR on ESP-IDF
#                         (use dmq::detail::Immortal<T> / ImmortalLock)
#   - iostream symbols    std::ostream/istream/ios_base/stringstream, cout/cerr:
#                         ~200 KB of flash ("Byte Buffers, Not Streams")
#   - __cxa_throw         a throw in an -fno-exceptions build (use BAD_ALLOC()/DMQ_ASSERT)
#   - _Lock_policy)0      (--lock-policy) a non-atomic std::shared_ptr: libstdc++
#                         built without threads (see port/os/common/libstdcxx)
#
# Usage:
#   scripts/check_objects.sh [--lock-policy] <file.o>...
#   NM=arm-none-eabi-nm by default; set NM to use another.
#
# Exit code 0 if clean, 1 on any banned symbol (printed as ::error under GitHub Actions).

set -u
NM="${NM:-arm-none-eabi-nm}"
LOCK_POLICY=0
OBJS=()
for arg in "$@"; do
    case "$arg" in
        --lock-policy) LOCK_POLICY=1 ;;
        *) OBJS+=("$arg") ;;
    esac
done
if [ ${#OBJS[@]} -eq 0 ]; then
    echo "usage: $0 [--lock-policy] <file.o>..." >&2
    exit 2
fi

fail=0
report() {   # <object> <message> <matching symbols>
    echo "::error::$1: $2"
    echo "$3" | sed 's/^/    /'
    fail=1
}

for obj in "${OBJS[@]}"; do
    if [ ! -f "$obj" ]; then
        echo "::error::$obj: not found"
        fail=1
        continue
    fi
    undef="$("$NM" -u "$obj")"
    all="$("$NM" -C "$obj")"

    hits="$(echo "$undef" | grep -E '__atomic_')"
    [ -n "$hits" ] && report "$obj" "calls libatomic (__atomic_*): an atomic read-modify-write or a 64-bit std::atomic; it won't link on a Cortex-M" "$hits"

    hits="$(echo "$undef" | grep -E '__cxa_guard_')"
    [ -n "$hits" ] && report "$obj" "calls __cxa_guard_* (a guarded static): use dmq::detail::Immortal<T>" "$hits"

    hits="$(echo "$all" | grep -E 'std::(basic_ostream|basic_istream|basic_iostream|basic_ios<|ios_base|basic_stringbuf|basic_filebuf|basic_(o|i)?stringstream|basic_(o|i)?fstream)|std::(cout|cerr|clog|cin)\b')"
    [ -n "$hits" ] && report "$obj" "uses iostreams (~200 KB of flash): use printf/snprintf or DMQ_LOG_*" "$hits"

    hits="$(echo "$undef" | grep -E '__cxa_throw|__cxa_allocate_exception')"
    [ -n "$hits" ] && report "$obj" "throws in an embedded build: use BAD_ALLOC() or DMQ_ASSERT()" "$hits"

    if [ "$LOCK_POLICY" -eq 1 ]; then
        hits="$(echo "$all" | grep -F '_Lock_policy)0')"
        [ -n "$hits" ] && report "$obj" "contains a non-atomic std::shared_ptr (_Lock_policy)0): libstdc++ without threads; see port/os/common/libstdcxx" "$hits"
    fi
done

[ "$fail" -eq 0 ] && echo "check_objects: ${#OBJS[@]} object(s) clean"
exit "$fail"
