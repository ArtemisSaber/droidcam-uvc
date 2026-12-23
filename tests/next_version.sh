#!/bin/sh
# Checks .github/next-version.sh.
fail=0
is() { got=$(.github/next-version.sh "$1" "$2" 2>/dev/null) || got=error; [ "$got" = "$3" ] || { echo "next version of '$1' with '$2': $got, not $3"; fail=1; }; }
is '' '' v1.0.0
is v1.2.3 '' v1.2.4
is v1.2.9 'bug docs' v1.2.10
is v1.2.3 'bug minor' v1.3.0
is v1.2.3 'minor major' v2.0.0
is v1.2.3 'minor-fix' v1.2.4
is nonsense '' error
is v1.2 '' error
[ $fail = 0 ] && echo "next version: ok"
exit $fail
