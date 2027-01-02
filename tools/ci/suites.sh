# SPDX-License-Identifier: BSD-2-Clause-Patent
# shellcheck shell=bash
# What unit.sh and kernel/boots.sh share: suites with one line each, their logs and GitHub's annotations. Sourced with
# R (this repo, also the current folder), OUT, L (log folder), only (wanted suites), J (jobs) and LIMIT (seconds) set.
nfail=0 nok=0 nskip=0

say() { echo "$*" | tee -a "$OUT/summary.txt"; }
wanted() { [ "$only" = "  " ] || [[ $only == *" $1 "* ]]; }
step() { echo "+ $*"; timeout -k 10 "$LIMIT" "$@"; local r=$?; [ $r != 124 ] || echo "${0##*/}: stopped after $LIMIT s"; return $r; }

# build, then run each line of the test recipe (-i: also after a failing one; "(ignored)" below counts them)
mk() {   # mk DIR BUILD-TARGET TEST-TARGET [VAR=...]
	local d=$1 b=$2 t=$3; shift 3
	step make -k -j"$J" -C "$d" "$@" "$b" || return 1
	[ "$t" = - ] || step make -i -C "$d" "$@" "$t"
}

# On GitHub a run's log needs a login, its annotations do not: one for each failed suite (8 at most), one with the summary.
note() {   # note KIND TITLE < TEXT
	local t
	t=$(head -c 3000 | iconv -f UTF-8 -t ASCII//TRANSLIT -c 2> /dev/null | tr -d '\000-\010\013-\037')
	t=${t//'%'/%25}; t=${t//$'\n'/%0A}
	echo "::$1 title=$2::${t:0:3500}"
}
notes() {   # notes TITLE: the whole summary as notices, each of less than the 3000 bytes that note keeps
	local l part= i=1
	while IFS= read -r l; do
		[ $((${#part} + ${#l})) -lt 2900 ] || { note notice "$1, part $i" <<< "$part"; i=$((i + 1)) part=; }
		part+=$l$'\n'
	done < "$OUT/summary.txt"
	note notice "$1$([ $i = 1 ] || echo ", part $i")" <<< "$part"
}
# the lines of a log that say what failed: "file:line: error:", FAIL..., make's failed commands, each with what came before
matter() {
	grep -nE -B "$2" '^make.*(\(ignored\)|Error [0-9]+)$|(^|[^A-Za-z])(FAIL|FAILED|MISMATCH)([^A-Za-z]|$)|error:|undefined reference|[Ss]egmentation|Sanitizer|^(unit|kernel|boots)\.sh:' "$1" | cut -c1-300
}

skip() {   # skip SUITE REASON
	wanted "$1" || return 0
	nskip=$((nskip + 1)); say "$(printf '%-18s skipped: %s' "$1" "$2")"
}

lacks() {   # as skip, but a failure where everything must be there (XNU_UM_TEST_ALL=1)
	[ "${XNU_UM_TEST_ALL:-}" = 1 ] || { skip "$@"; return; }
	wanted "$1" || return 0
	nfail=$((nfail + 1)); say "$(printf '%-18s FAILED: %s' "$1" "$2")"
	[ -z "${GITHUB_ACTIONS:-}" ] || echo "::error title=$1::$2"
}

suite() {   # suite NAME COMMAND...
	local n=$1 f=$L/$1.log r bad left s=$SECONDS; shift
	wanted "$n" || return 0
	"$@" < /dev/null > "$f" 2>&1; r=$?
	bad=$(grep -E '^make(\[[0-9]+\])?: .*\(ignored\)$' "$f" | grep -vc 'Error 77 (ignored)$')
	left=$(grep -E '(^|[^A-Za-z_])(SKIP|SKIPPED|[Ss]kipped|skipping|not run)([^A-Za-z_=]|$)|Error 77 \(ignored\)$' "$f" |
		grep -vE '^#|^\+|^(g?cc|make -) |skipped while|eviction skipped|not run by Linux|^unmount\([0-9]+\) /[^ ]* ?skipped$' | sort -u)
	if [ $r = 77 ]; then
		nskip=$((nskip + 1)); say "$(printf '%-18s skipped' "$n")"
	elif [ $r != 0 ] || [ "$bad" != 0 ]; then
		nfail=$((nfail + 1)); say "$(printf '%-18s FAILED (exit %s, %s failed commands, %s s), see %s' "$n" $r "$bad" $((SECONDS - s)) "log/$n.log")"
		[ -z "${GITHUB_ACTIONS:-}" ] || echo "::group::$n: log"
		matter "$f" 0 | head -n 80
		echo "--- last lines"; tail -n "$([ -n "${GITHUB_ACTIONS:-}" ] && echo 300 || echo 30)" "$f" | cut -c1-400
		if [ -n "${GITHUB_ACTIONS:-}" ]; then
			echo "::endgroup::"
			[ $nfail -gt 8 ] || { echo "exit $r, $bad failed commands"; matter "$f" 3 | head -c 1900; echo; echo "--- last lines"
				tail -n 12 "$f" | cut -c1-200 | tail -c 900; } | note error "$n"
		fi
	else
		nok=$((nok + 1)); say "$(printf '%-18s ok (%s s)%s' "$n" $((SECONDS - s)) "${left:+, but left out:}")"
	fi
	[ -z "$left" ] || say "$(cut -c1-200 <<< "$left" | sed 's/^/    /')"
}

tell() { ! wanted "$1" || say "$(grep -E "$2" "$L/$1.log" | cut -c1-200 | sed 's/^/    /')"; }   # tell SUITE PATTERN: lines of its log
timed() { "$@" 2>&1 | while IFS= read -r l; do echo "$l"; [[ $l != /*/test-* ]] || { l=${l%% *}; echo "# at $((SECONDS - s)) s: ${l##*/}"; }; done; return "${PIPESTATUS[0]}"; }
