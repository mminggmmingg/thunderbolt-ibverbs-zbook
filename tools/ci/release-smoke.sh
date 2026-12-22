#!/usr/bin/env bash
# Test tools/ci/release.sh in a throwaway repository.

set -euo pipefail

repo_root="$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@example.invalid
export GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@example.invalid

cd "$tmp"
git init -q .
mkdir -p tools/ci kernel
cp "$repo_root/tools/ci/release.sh" tools/ci/
cp "$repo_root/dkms.conf" .
printf 'x\n' >README.md
printf 'x\n' >kernel/main.c
git add .
git commit -q -m init
git tag -a v1.0.0 -m v1.0.0

change() { # file, commit message
	printf 'y\n' >>"$1"
	git commit -q -m "$2" -- "$1"
}

expect() { # expected output, release.sh arguments
	local want="$1" got
	shift
	got="$(tools/ci/release.sh "$@")"
	if [[ "$got" != "$want" ]]; then
		printf 'error: release.sh %s: got "%s", expected "%s"\n' "$*" "$got" "$want" >&2
		exit 1
	fi
}

release() { # version
	tools/ci/release.sh commit "$1"
	[[ "$(git describe --tags --exact-match)" == "v$1" ]]
	[[ "$(git show HEAD:dkms.conf | awk -F'"' '/^PACKAGE_VERSION=/ { print $2 }')" == "$1" ]]
	[[ -z "$(git status --porcelain)" ]]
	expect "" next
}

expect "" next
change README.md 'README: words'
expect "" next
expect 1.0.1 next patch
change kernel/main.c 'kernel: fix'
expect 1.0.1 next
[[ "$(tools/ci/release.sh notes)" == *$'\n- kernel: fix ('* ]]
release 1.0.1
change README.md 'README: more words'
expect "" next
change kernel/main.c $'kernel: feature\n\nText.\n\nRelease: minor\nCo-Authored-By: a <a@example.invalid>'
change kernel/main.c 'kernel: fix after the feature'
expect 1.1.0 next
release 1.1.0
change kernel/main.c $'kernel: break the wire format\n\nRelease: major'
change kernel/main.c $'kernel: feature\n\nRelease: minor'
expect 2.0.0 next
release 2.0.0
for _ in 1 2 3 4 5 6 7 8 9 10; do
	change kernel/main.c 'kernel: fix'
	release "$(tools/ci/release.sh next)"
done
change kernel/main.c 'kernel: fix'
expect 2.0.11 next
if tools/ci/release.sh next huge 2>/dev/null || tools/ci/release.sh commit 1.x 2>/dev/null; then
	printf 'error: a bad argument was accepted\n' >&2
	exit 1
fi
printf 'release.sh OK\n'
