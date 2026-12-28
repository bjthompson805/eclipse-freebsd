#!/bin/sh
# Check osascript(1): the clipboard and file commands of AppleScript's Standard Additions.
# Contract: osascript(1), and the AppleScript Language Guide's "Commands Reference" and
# "Error Numbers and Error Messages".
#
# Usage: sh osascript.sh /path/to/darling/osascript [clipboard]
#   clipboard   also check the clipboard commands, which REPLACES what is on the clipboard

[ $# -ge 1 ] && [ -x "$1" ] || { echo "Usage: $0 /path/to/darling/osascript [clipboard]" >&2; exit 2; }
OSA=$1
T=$(mktemp -d "${TMPDIR:-/tmp}/darling-osascript.XXXXXX") || exit 2
trap 'rm -rf "$T"' 0
trap 'exit 2' HUP INT TERM
checks=0
fails=0

result() {
	checks=$((checks + 1))
	if [ "$2" = "$3" ]; then
		echo "PASS: $1"
	else
		fails=$((fails + 1))
		printf 'FAIL: %s\n  expected: %s\n  got:      %s\n' "$1" "$2" "$3"
	fi
}
# check NAME EXPECTED-OUTPUT ARGUMENTS...
check() {
	name=$1; expected=$2; shift 2
	result "$name" "$expected" "$("$OSA" "$@" 2>/dev/null </dev/null)"
}
# check_error NAME KIND NUMBER ARGUMENTS...: status 1, and the error's kind and number on stderr
check_error() {
	name=$1; expected="1 $2 ($3)"; shift 3
	out=$("$OSA" "$@" 2>&1 >/dev/null </dev/null)
	status=$?
	out=$(echo "$out" | sed -nE 's/^(syntax|execution) error: .*\((-[0-9]+)\)$/\1 (\2)/p')
	result "$name" "$expected" "$status $out"
}

check "text" 'hello' -e '"hello"'
check "text, recompilable form" '"a \"b\""' -s s -e '"a \"b\""'
check "integer as text" '42' -e '42 as text'
check "variables ignore case" 'v' -e 'set Some_Name to "v"' -e 'get some_name'
check "comments and empty lines" '1' -e '-- a comment' -e '' -e '1 # another'
check "return ends the script" '1' -e 'return 1' -e '2'
check "POSIX path of a file" "$T/no such" -e "POSIX path of (POSIX file \"$T/no such\")"
check "POSIX path of a folder ends in a slash" "$T/" -e "POSIX path of (POSIX file \"$T\")"
result "a script on standard input" 'in' "$(echo '"in"' | "$OSA")"
echo '"file"' > "$T/script.applescript"
check "a script file" 'file' "$T/script.applescript"

check "write gives no result" '' \
	-e "set fp to open for access POSIX file \"$T/out\" with write permission" \
	-e 'write "abc" to fp' -e 'write "def" to fp' -e 'close access fp'
result "write goes on where it stopped" 'abcdef' "$(cat "$T/out")"
check "read" 'abcdef' -e "read POSIX file \"$T/out\""
check "set eof" 'ab' -e "set eof of (POSIX file \"$T/out\") to 2" -e "read (POSIX file \"$T/out\")"
check "write UTF-8" '' -e "write \"é✓\" to (POSIX file \"$T/utf8\") as «class utf8»"
result "written UTF-8" 'é✓' "$(cat "$T/utf8")"
check "read UTF-8" 'é✓' -e "read (POSIX file \"$T/utf8\") as «class utf8»"
printf '\211PNG' > "$T/png"
check "read as data" '«data PNGf89504E47»' -e "read (POSIX file \"$T/png\") as «class PNGf»"
check "write data" '' -e "set d to read (POSIX file \"$T/png\") as «class PNGf»" \
	-e "write d to POSIX file \"$T/copy\""
result "written data" "$(od -An -tx1 "$T/png")" "$(od -An -tx1 "$T/copy")"

check_error "missing file" execution -43 -e "read POSIX file \"$T/missing\""
: > "$T/empty"
check_error "empty file" execution -39 -e "read POSIX file \"$T/empty\""
check_error "a number that isn't an open file" execution -38 -e 'write "x" to 1'
check_error "closing twice" execution -38 -e "set f to open for access POSIX file \"$T/png\"" \
	-e 'close access f' -e 'close access f'
check_error "undefined variable" execution -2753 -e 'nothing'
check_error "coercion" execution -1700 -e '"text" as «class PNGf»'
check_error "unterminated text" syntax -2741 -e '"abc'
check_error "unknown command" syntax -2741 -e 'tell application "Finder" to activate'
check_error "trailing words" syntax -2741 -e '1 2'
check_error "a syntax error keeps earlier lines from running" syntax -2741 \
	-e "write \"x\" to POSIX file \"$T/never\"" -e 'set'
result "nothing was written" 'absent' "$([ -e "$T/never" ] && echo present || echo absent)"

if [ "${2:-}" = clipboard ]; then
	check "set the clipboard to text" '' -e 'set the clipboard to "clip é"'
	check "the clipboard" 'clip é' -e 'the clipboard'
	check "the clipboard as text" 'clip é' -e 'the clipboard as text'
	check_error "no picture on the clipboard" execution -1700 -e 'the clipboard as «class PNGf»'
	check "set the clipboard to data" '' \
		-e "set the clipboard to (read (POSIX file \"$T/png\") as «class PNGf»)"
	check "the clipboard as data" '«data PNGf89504E47»' -e 'the clipboard as «class PNGf»'
	check "set the clipboard to a file" '' -e "set the clipboard to POSIX file \"$T/png\""
	check "the clipboard as a file" "$T/png" -e 'get POSIX path of (the clipboard as «class furl»)'
fi

echo "$checks checks, $fails failed"
[ $fails -eq 0 ]
