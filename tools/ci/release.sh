#!/usr/bin/env bash
# Version numbers for the default branch. PACKAGE_VERSION in dkms.conf is the
# only place a version is written; .github/workflows/version.yml calls this
# script after its checks pass.

set -euo pipefail

usage() {
	cat <<'EOF'
Usage:
  tools/ci/release.sh next [patch|minor|major]
      Print the next version. Without a level, print nothing if no file that
      ends up in the module, the provider or a package changed since the last
      tag. The level is then the highest "Release:" trailer of the commits
      since that tag, or patch.
  tools/ci/release.sh notes
      Print the commits since the last tag as release notes.
  tools/ci/release.sh commit VERSION
      Write VERSION to dkms.conf, commit it and tag it vVERSION.
EOF
}

cd "$(dirname -- "${BASH_SOURCE[0]}")/../.."

shipped=(kernel proto userspace/usb4_rdma packaging Makefile dkms.conf)

last_tag() {
	git describe --tags --abbrev=0 --match 'v[0-9]*.[0-9]*.[0-9]*'
}

next_version() {
	local level="${1:-}" tag major minor patch

	tag="$(last_tag)"
	if [[ -z "$level" ]]; then
		if git diff --quiet "$tag" HEAD -- "${shipped[@]}"; then
			return 0
		fi
		level="$(git log --format='%(trailers:key=Release,valueonly)' "$tag..HEAD" |
			awk '
				$1 == "major" { major = 1 }
				$1 == "minor" { minor = 1 }
				END { print major ? "major" : minor ? "minor" : "patch" }')"
	fi

	if [[ ! "$tag" =~ ^v([0-9]+)\.([0-9]+)\.([0-9]+)$ ]]; then
		printf 'error: last tag %s is not vX.Y.Z\n' "$tag" >&2
		return 1
	fi
	major="${BASH_REMATCH[1]}" minor="${BASH_REMATCH[2]}" patch="${BASH_REMATCH[3]}"
	case "$level" in
	major) printf '%d.0.0\n' "$((major + 1))" ;;
	minor) printf '%d.%d.0\n' "$major" "$((minor + 1))" ;;
	patch) printf '%d.%d.%d\n' "$major" "$minor" "$((patch + 1))" ;;
	*)
		printf 'error: unknown level %s\n' "$level" >&2
		return 1
		;;
	esac
}

release_notes() {
	local tag

	tag="$(last_tag)"
	printf 'Changes since %s:\n\n' "$tag"
	git log --no-merges --format='- %s (%h)' "$tag..HEAD"
	printf '\nCI built the module and ran the smoke tests. It did not run it on hardware.\n'
}

commit_version() {
	local version="$1"

	if [[ ! "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
		printf 'error: %s is not X.Y.Z\n' "$version" >&2
		return 1
	fi
	sed -i "s/^PACKAGE_VERSION=.*/PACKAGE_VERSION=\"$version\"/" dkms.conf
	grep -qx "PACKAGE_VERSION=\"$version\"" dkms.conf
	git commit -q -m "Release v$version" -- dkms.conf
	git tag -a "v$version" -m "v$version"
}

case "${1:-}" in
next) next_version "${2:-}" ;;
notes) release_notes ;;
commit) commit_version "${2:?version}" ;;
-h | --help) usage ;;
*)
	usage >&2
	exit 2
	;;
esac
