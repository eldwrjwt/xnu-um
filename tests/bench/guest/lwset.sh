#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/bench/guest/lwset.sh [show|dockoff|dockon|langset|langrestore]...: set user defaults for the NEXT boot of this
# root (perf agent, diagnostic A/Bs; run after lw.sh in the same BENCH_CMD), as the GUI user (uid 501), and print the
# state ("@@PERF lwset ..."). dockoff / dockon: com.apple.dock launchanim false / true (Desktop & Dock > "Animate
# opening applications"). langset: saves the global domain to /private/var/tmp/lwset-global-orig.plist (once), then
# AppleLanguages (en-001) + AppleLocale en_001: what the image resolves to with neither set (Da 17:34: ui locale en_001,
# languages en-001), so the shown language and formats stay the same (lwrule amendment 4; was en-US / en_US). langrestore: imports the saved global domain back (undoes langset).
U=$(/usr/bin/id -un 501)
asu() { /bin/launchctl asuser 501 /usr/bin/sudo -u "$U" "$@"; }
SAVE=/private/var/tmp/lwset-global-orig.plist
show() {
	echo "@@PERF lwset $1 launchanim=$(asu /usr/bin/defaults read com.apple.dock launchanim 2>&1 | head -1)" \
	    "AppleLanguages=$(asu /usr/bin/defaults read -g AppleLanguages 2>&1 | tr -d ' \n' | head -c 80)" \
	    "AppleLocale=$(asu /usr/bin/defaults read -g AppleLocale 2>&1 | head -1)"
	# what the UI uses: current locale, preferred languages, a formatted date and number (G arms: must not change)
	asu /usr/bin/osascript -l JavaScript -e 'ObjC.import("Foundation"); var L = $.NSLocale.currentLocale; var f = $.NSDateFormatter.alloc.init; f.dateStyle = 3; f.timeStyle = 1; f.locale = L; var n = $.NSNumberFormatter.alloc.init; n.numberStyle = 1; n.locale = L; "locale=" + L.localeIdentifier.js + " languages=" + ObjC.deepUnwrap($.NSLocale.preferredLanguages).join(",") + " date=" + f.stringFromDate($.NSDate.dateWithTimeIntervalSince1970(1766620800)).js + " number=" + n.stringFromNumber(1234567.891).js' 2>&1 | head -2 | sed "s/^/@@PERF lwset $1 ui /"
}
for m in "$@"; do
	case $m in
	show) ;;
	dockoff) asu /usr/bin/defaults write com.apple.dock launchanim -bool false ;;
	dockon) asu /usr/bin/defaults write com.apple.dock launchanim -bool true ;;
	langset)
		[ -f "$SAVE" ] || asu /usr/bin/defaults export -g - > "$SAVE"
		asu /usr/bin/defaults write -g AppleLanguages -array en-001
		asu /usr/bin/defaults write -g AppleLocale -string en_001
		;;
	langrestore) [ -s "$SAVE" ] && asu /usr/bin/defaults import -g - < "$SAVE" ;;
	*) echo "@@PERF lwset unknown $m" ;;
	esac
	sleep 2
	show "after-$m"
done
/bin/sync
