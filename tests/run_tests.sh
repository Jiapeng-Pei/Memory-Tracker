#!/bin/bash
# Usage: run_tests.sh LIBRARY CASES_BINARY
lib=$(realpath "$1")
cases=$(realpath "$2")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work" || exit 1
ulimit -c 0
failed=0

# Runs a command under the tracker; leading VAR=value arguments are passed on.
tracked() {
    timeout 60 env LD_PRELOAD="$lib" "$@"
}

# check NAME COMMAND...: the command must succeed.
check() {
    local name=$1
    shift
    rm -f mem_info.log handle_info.log
    if "$@" >output.txt 2>&1; then
        echo "ok    $name"
    else
        echo "FAIL  $name"
        head -n 5 output.txt | sed 's/^/        /'
        failed=1
    fi
}

exit_report() {
    tracked "$cases" leak &&
        grep -q 'Not freed: 3702 bytes in 3 block(s)' mem_info.log &&
        grep -q 'leak_here' mem_info.log
}

expired_once() {
    tracked LEAK_EXPIRE=100 "$cases" expire &&
        [ "$(grep -c 'Detect Expire: 1234 bytes' mem_info.log)" = 3 ]
}

not_expired_yet() {
    tracked LEAK_EXPIRE=60000 "$cases" expire && ! grep -q 'Detect Expire' mem_info.log
}

trace_off() {
    tracked INS_TRACE=0 LEAK_EXPIRE=100 "$cases" expire &&
        ! grep -q -e 'Detect Expire' -e 'leak_here' mem_info.log
}

debug_switch() {
    tracked DEBUG=0 "$cases" leak && ! grep -q -e '--insert' mem_info.log &&
        tracked DEBUG=1 "$cases" leak && grep -q -e '--insert' mem_info.log
}

file_handles() {
    tracked "$cases" files &&
        grep -q "filepath = $PWD/xxx" handle_info.log &&
        grep -q 'filepath = (unknown)' handle_info.log
}

# The program reuses the descriptor number of our log for its own file.
closed_descriptors() {
    tracked "$cases" closed_descriptors &&
        [ ! -s mine.txt ] && grep -q 'malloc (777' mem_info.log
}

same_output() {
    diff <("$@" 2>&1) <(tracked "$@" 2>&1)
}

for name in alignment realloc_moves realloc_zero aligned_functions overflow threads; do
    check "$name" tracked "$cases" "$name"
done
for name in exit_report expired_once not_expired_yet trace_off debug_switch \
            file_handles closed_descriptors; do
    check "$name" "$name"
done
check "run ls" same_output /bin/ls -l /usr
check "run cat" same_output /bin/cat /etc/passwd
if command -v python3 >/dev/null; then
    check "run python3" same_output python3 -c 'import json, threading; print(json.dumps([1, 2]))'
fi

exit $failed
