#!/bin/bash
# ADR-3361: a linked program must import the typeinfo of the standard exceptions from the C++ library, never define it.
# A file built with -fno-rtti emits private copies, the linker uses them for the whole program, and a
# `catch (const std::exception&)` then misses everything the library throws.
#
#   tools/ci/check_std_typeinfo.sh BINARY [BINARY...]     exit 1 and the names when one is defined in a binary
set -u
# Everything in std:: itself (St...), and the exceptions of std::__1 that the library exports. A header-only one such as
# std::format_error is each program's own by design and is not listed.
NAMES='__ZTI(St[0-9]+[a-z_]+|NSt3__1(12system_error|12future_error|11regex_error|19bad_optional_access|18bad_variant_access|12bad_any_cast|17bad_function_call|4__fs10filesystem16filesystem_error)E)$'
status=0
for binary in "$@"; do
    symbols=$(nm -m "$binary") || { echo "check_std_typeinfo: cannot read $binary" >&2; exit 2; }
    own=$(grep -v '(undefined)' <<<"$symbols" | grep -E " $NAMES" | awk '{print $NF}')
    if [ -n "$own" ]; then
        echo "check_std_typeinfo: $binary defines its own typeinfo for:" >&2
        echo "$own" >&2
        echo "A file built with -fno-rtti is the usual cause (ADR-3361)." >&2
        status=1
    fi
done
exit $status
