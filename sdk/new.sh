#!/bin/sh
# new.sh NAME: a plugin folder that builds, from template/ (make new NAME=foo)
set -eu
cd "$(dirname "$0")/.."
name=${1:-}
if ! echo "$name" | grep -Eqx '[a-z][a-z0-9_]{0,7}'; then
	echo 'usage: make new NAME=foo (a-z, 0-9 and _, up to 8)' >&2
	exit 1
fi
if [ -e "$name" ]; then
	echo "$name/ is there already" >&2
	exit 1
fi
id=$(echo "$name" | tr a-z A-Z)
mkdir "$name"
sed "s/TEMPLATE/$id/" template/plugin.toml > "$name/plugin.toml"
cp template/template.c "$name/$name.c"
cp template/logo.svg template/logo.png "$name/"
echo "made $name/: edit $name.c, plugin.toml and logo.png, then make"
