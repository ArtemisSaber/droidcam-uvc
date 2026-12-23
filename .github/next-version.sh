#!/bin/sh
# usage: next-version.sh LAST_TAG "LABELS"
# Prints the tag after LAST_TAG (empty: there is none yet). The pull request's labels choose the step:
# "major" or "minor"; otherwise it is a patch release.
set -eu
[ -n "$1" ] || { echo v1.0.0; exit; }
echo "$1" | grep -Eqx 'v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)' || { echo "not a version tag: $1" >&2; exit 1; }
IFS=. read -r major minor patch <<EOF
${1#v}
EOF
case " $2 " in
    *" major "*) echo "v$((major + 1)).0.0" ;;
    *" minor "*) echo "v$major.$((minor + 1)).0" ;;
    *) echo "v$major.$minor.$((patch + 1))" ;;
esac
