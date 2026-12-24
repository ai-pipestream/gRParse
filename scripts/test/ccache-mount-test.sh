#!/bin/sh
# Pins what `scripts/ccache-mount.sh save` says about the directory it
# copied out: "kept=true" only when it holds a compiled object. A fake
# docker stands in for the builder, so no image is built. Run from the repo
# root.
set -eu

root=$PWD
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/bin"
fail=0

# The fake writes the files named in $MOUNT_FILES to the --output directory,
# the way BuildKit's local output does, or fails when $MOUNT_FAILS is set.
cat > "$tmp/bin/docker" <<'FAKE'
#!/bin/sh
set -eu
cat > /dev/null
[ -z "${MOUNT_FAILS:-}" ] || exit 1
while [ $# -gt 0 ]; do
  case "$1" in --output) out=${2#*dest=} ;; esac
  shift
done
mkdir -p "$out"
for file in $MOUNT_FILES; do
  mkdir -p "$out/$(dirname "$file")"
  echo x > "$out/$file"
done
FAKE
chmod +x "$tmp/bin/docker"

# save <files in the mount>: runs it over a directory with an old cache.
save() {
  rm -rf "$tmp/cache"
  mkdir -p "$tmp/cache/0"
  echo old > "$tmp/cache/0/oldR"
  : > "$tmp/output"
  MOUNT_FILES=$1 GITHUB_OUTPUT="$tmp/output" PATH="$tmp/bin:$PATH" \
    sh "$root/scripts/ccache-mount.sh" save cpu amd64 "$tmp/cache" > "$tmp/log" 2>&1
}

save "0/a/1234R 0/a/5678M stats"
if [ "$(cat "$tmp/output")" != kept=true ]; then
  echo "FAIL: a mount with a compiled object is not kept" >&2
  fail=1
fi

for files in "" "CACHEDIR.TAG 0/stats 0/a/5678M"; do
  save "$files"
  if [ -s "$tmp/output" ] || ! grep -q '::warning::ccache-mount' "$tmp/log"; then
    echo "FAIL: a mount with '$files' is kept, or nothing says it is not" >&2
    fail=1
  fi
done

# A builder that fails is a failed step, not a cache left out.
if (MOUNT_FAILS=1; export MOUNT_FAILS; save ""); then
  echo "FAIL: a failed copy passes" >&2
  fail=1
fi

[ "$fail" -eq 0 ] && echo "ccache-mount-test: ok"
exit "$fail"
