#!/bin/sh
# Validate a cmus Protocol v1 streaming provider executable.
set -eu

if [ $# -lt 1 ]; then
	printf 'usage: %s <provider-executable> [--live]\n' "$0" >&2
	exit 2
fi

provider=$1
live_check=0
if [ "${2:-}" = "--live" ]; then
	live_check=1
fi

fail() {
	printf 'FAIL: %s\n' "$1" >&2
	exit 1
}

[ -f "$provider" ] || fail "not a regular file: $provider"
[ -x "$provider" ] || fail "not executable (run chmod +x): $provider"

info_out=$("$provider" info) || fail "'info' exited non-zero"
[ -n "$info_out" ] || fail "'info' produced empty output"

# Check no ANSI escape sequences
if printf '%s' "$info_out" | grep -q "$(printf '\033')"; then
	fail "'info' output contains ANSI escape codes"
fi

proto=$(printf '%s\n' "$info_out" | awk -F '\t' '$1 == "protocol" { print $2; exit }')
name=$(printf '%s\n' "$info_out" | awk -F '\t' '$1 == "name" { print $2; exit }')
caps=$(printf '%s\n' "$info_out" | awk -F '\t' '$1 == "capabilities" { print $2; exit }')

[ "$proto" = "1" ] || fail "expected protocol=1, got '${proto}'"
[ -n "$name" ] || fail "missing 'name' in info output"
printf '%s' "$name" | grep -Eq '^[a-z0-9_-]+$' || fail "invalid provider name '${name}'"
[ -n "$caps" ] || fail "missing 'capabilities' in info output"

printf 'OK: info valid (name=%s, protocol=%s, capabilities=%s)\n' "$name" "$proto" "$caps"

validate_items() {
	awk -F '\t' '
	NF == 0 { next }
	$1 == "dir" {
		if (NF < 3 || $2 == "" || $3 == "") {
			printf "invalid dir row at line %d: %s\n", NR, $0 > "/dev/stderr"
			exit 1
		}
		next
	}
	$1 == "track" {
		if (NF < 7 || $2 == "" || $3 == "") {
			printf "invalid track row at line %d: %s\n", NR, $0 > "/dev/stderr"
			exit 1
		}
		if ($7 != "file" && $7 != "live") {
			printf "invalid media kind at line %d: %s\n", NR, $7 > "/dev/stderr"
			exit 1
		}
		next
	}
	$1 == "more" {
		if (NF < 2 || $2 == "") {
			printf "invalid more row at line %d: %s\n", NR, $0 > "/dev/stderr"
			exit 1
		}
		next
	}
	{
		printf "unknown record type at line %d: %s\n", NR, $1 > "/dev/stderr"
		exit 1
	}
	'
}

if [ "$live_check" -eq 1 ]; then
	case ",$caps," in
	*,browse,*)
		browse_out=$("$provider" browse) || fail "'browse' exited non-zero"
		printf '%s\n' "$browse_out" | validate_items || fail "'browse' output failed schema check"
		count=$(printf '%s\n' "$browse_out" | grep -c . || true)
		printf 'OK: browse returned %d valid rows\n' "$count"
		;;
	esac
	case ",$caps," in
	*,search,*)
		search_out=$("$provider" search "kahf") || fail "'search' exited non-zero"
		printf '%s\n' "$search_out" | validate_items || fail "'search' output failed schema check"
		count=$(printf '%s\n' "$search_out" | grep -c . || true)
		printf 'OK: search returned %d valid rows\n' "$count"
		;;
	esac
fi

printf 'PASS: %s\n' "$provider"
