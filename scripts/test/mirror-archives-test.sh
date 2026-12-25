#!/bin/sh
# Pins scripts/mirror-ort-archives.sh and the OpenCV download of the three
# Dockerfiles. Run from the repository root. Fakes stand in for curl, gh and
# sleep, so it needs no network and no token. The script runs on copies of the
# files it reads, in which small archives and their checksums take the place of
# the real ones.
set -eu

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=0
tree=$work/tree bin=$work/bin state=$work/state
files='Dockerfile Dockerfile.cpu Dockerfile.openvino'
release=https://github.com/ai-pipestream/gRParse/releases/download/ort-archives-1
upstream=https://github.com/opencv/opencv/archive/refs/tags
opencv=opencv-5.0.0.tar.gz
ort=onnxruntime-linux-x64-1.30.0.tgz
names="onnxruntime-linux-x64-1.30.0.tgz onnxruntime-linux-aarch64-1.30.0.tgz
onnxruntime-linux-x64-1.24.1.tgz onnxruntime-linux-x64-gpu_cuda13-1.30.0.tgz $opencv"
seed=opt/grparse-seed/_deps/onnxruntime-subbuild/onnxruntime-populate-prefix/src

check() {
  # check NAME EXPECTED ACTUAL
  if [ "$2" != "$3" ]; then
    echo "FAIL: $1: expected '$2', got '$3'" >&2
    fail=1
  fi
}

says() {
  # says NAME TEXT: the last run's report has TEXT
  if ! grep -qF -- "$2" "$work/log"; then
    echo "FAIL: $1: the report does not say '$2':" >&2
    cat "$work/log" >&2
    fail=1
  fi
}

sum_of() { sha256sum "$1" | cut -d' ' -f1; }

mkdir -p "$bin"
# Serves what $state holds and answers 22, as `curl -f` does, for the rest.
cat >"$bin/curl" <<'FAKE'
#!/bin/sh
out= url=
while [ $# -gt 0 ]; do
  case "$1" in
    -o) out=$2; shift ;;
    -H|--retry|--retry-delay) shift ;;
    https://*) url=$1 ;;
  esac
  shift
done
echo "$url" >>"$FAKE_STATE/asked"
case "$url" in
  https://auth.docker.io/token*) echo '{"token":"t"}'; exit 0 ;;
  https://registry-1.docker.io/v2/pipestreamai/grparse-deps/manifests/*)
    echo '{"layers":[{"size":1,"digest":"sha256:small"},{"size":2,"digest":"sha256:big"}]}'; exit 0 ;;
  https://registry-1.docker.io/v2/pipestreamai/grparse-deps/blobs/*) from=$FAKE_STATE/layers/${url##*/} ;;
  https://github.com/ai-pipestream/gRParse/releases/download/ort-archives-1/*)
    from=$FAKE_STATE/release/${url##*/}
    # An uploaded file is refused as many times as late says.
    if [ -f "$FAKE_STATE/uploaded" ] && [ "$(cat "$FAKE_STATE/late")" -gt 0 ]; then
      echo $(($(cat "$FAKE_STATE/late") - 1)) >"$FAKE_STATE/late"
      exit 22
    fi ;;
  https://github.com/opencv/opencv/archive/refs/tags/*) from=$FAKE_STATE/upstream/${url##*/} ;;
  *) exit 22 ;;
esac
[ -f "$from" ] || exit 22
# The Dockerfiles write to /tmp, which is not this test's to write to.
case "$out" in
  '') cat "$from" ;;
  /tmp/opencv.tar.gz) cp "$from" "$FAKE_STATE/built" ;;
  *) cp "$from" "$out" ;;
esac
FAKE
cat >"$bin/gh" <<'FAKE'
#!/bin/sh
for last; do :; done
case "$1 $2" in
  'release view') [ -d "$FAKE_STATE/release" ] ;;
  'release create') echo create >>"$FAKE_STATE/changed"; mkdir "$FAKE_STATE/release" ;;
  'release upload')
    [ -d "$FAKE_STATE/release" ] || exit 1
    echo "upload ${last##*/}" >>"$FAKE_STATE/changed"
    : >"$FAKE_STATE/uploaded"
    cp "$last" "$FAKE_STATE/release/" ;;
  *) echo "unexpected: gh $*" >&2; exit 1 ;;
esac
FAKE
printf '#!/bin/sh\n' >"$bin/sleep"
chmod +x "$bin/curl" "$bin/gh" "$bin/sleep"

fresh() {
  # fresh: the real files with small archives pinned, and a release that has
  # all of them
  rm -rf "$tree" "$state"
  mkdir -p "$tree/cmake" "$tree/scripts" "$state/release" "$state/upstream" \
    "$state/layers" "$work/seed/$seed"
  cp cmake/Dependencies.cmake "$tree/cmake/"
  cp scripts/mirror-ort-archives.sh "$tree/scripts/"
  for file in $files; do cp "$file" "$tree/"; done
  echo 0 >"$state/late"
  : >"$state/asked"
  : >"$state/changed"
  for name in $names; do
    echo "the bytes of $name" >"$state/release/$name"
    old=$(awk -v n="$name" '$1 == n { print $2 }' scripts/mirror-ort-archives.sh)
    [ -n "$old" ] || { echo "FAIL: $name is not in the script's list" >&2; exit 1; }
    new=$(sum_of "$state/release/$name")
    for file in cmake/Dependencies.cmake scripts/mirror-ort-archives.sh $files; do
      sed "s/$old/$new/g" "$tree/$file" >"$work/edited"
      cat "$work/edited" >"$tree/$file"
    done
    case "$name" in onnxruntime-*) cp "$state/release/$name" "$work/seed/$seed/" ;; esac
  done
  cp "$state/release/$opencv" "$state/upstream/5.0.0.tar.gz"
  tar -czf "$state/layers/sha256:big" -C "$work/seed" opt
  tar -czf "$state/layers/sha256:small" -C "$bin" sleep
}

run() {
  # run MODE: sets rc, changed (what gh was asked to change) and the report
  rc=0
  (cd "$tree" && env -u GITHUB_REPOSITORY FAKE_STATE="$state" PATH="$bin:$PATH" \
    sh scripts/mirror-ort-archives.sh "$1") >"$work/log" 2>&1 || rc=$?
  changed=$(tr '\n' ';' <"$state/changed")
}

fresh
for mode in check mirror; do
  run "$mode"
  check "all there, $mode: exit" 0 "$rc"
  check "all there, $mode: nothing changed" "" "$changed"
  for name in $names; do says "all there, $mode" "mirror-ort: ok $name"; done
done

fresh
rm "$state/release/$opencv"
run check
check "OpenCV missing, check: exit" 1 "$rc"
check "OpenCV missing, check: nothing changed" "" "$changed"
says "OpenCV missing, check" "$release/$opencv expected"
run mirror
check "OpenCV missing, mirror: exit" 0 "$rc"
check "OpenCV missing, mirror: uploaded" "upload $opencv;" "$changed"
check "OpenCV missing, mirror: the copy's checksum" "$(sum_of "$state/upstream/5.0.0.tar.gz")" \
  "$(sum_of "$state/release/$opencv")"
says "OpenCV missing, mirror" "mirror-ort: ok $opencv (mirrored)"

fresh
rm "$state/release/$opencv" "$state/upstream/5.0.0.tar.gz"
run mirror
check "upstream refuses: exit" 1 "$rc"
check "upstream refuses: nothing changed" "" "$changed"
check "upstream refuses: the report ends there" \
  "mirror-ort: $opencv is not served by $upstream/5.0.0.tar.gz" "$(tail -n 1 "$work/log")"

fresh
rm "$state/release/$opencv"
echo "other bytes" >"$state/upstream/5.0.0.tar.gz"
run mirror
check "upstream has other bytes: exit" 1 "$rc"
check "upstream has other bytes: nothing changed" "" "$changed"
says "upstream has other bytes" "not uploading"

fresh
echo "altered" >"$state/release/$opencv"
run mirror
check "a copy was altered: exit" 1 "$rc"
check "a copy was altered: not replaced" "" "$changed"
says "a copy was altered" "$opencv has sha256 $(sum_of "$state/release/$opencv")"

fresh
rm "$state/release/$ort"
run mirror
check "ONNX Runtime missing: exit" 0 "$rc"
check "ONNX Runtime missing: uploaded from the seed" "upload $ort;" "$changed"
check "ONNX Runtime missing: the copy's checksum" "$(sum_of "$work/seed/$seed/$ort")" \
  "$(sum_of "$state/release/$ort")"

fresh
rm "$state/release/$ort" "$state/layers/sha256:big"
run mirror
check "the seed lacks the archive: exit" 1 "$rc"
check "the seed lacks the archive: nothing changed" "" "$changed"
case "$(tail -n 1 "$work/log")" in
  "mirror-ort: $ort not found in "*) ;;
  *) check "the seed lacks the archive: the report ends there" "$ort not found" "$(tail -n 1 "$work/log")" ;;
esac

fresh
rm -r "$state/release"
run mirror
check "no release yet: exit" 0 "$rc"
check "no release yet: made once, all uploaded" \
  "create;$(for name in $names; do printf 'upload %s;' "$name"; done)" "$changed"

fresh
rm "$state/release/$opencv"
echo 5 >"$state/late"
run mirror
check "the copy is served late: exit" 0 "$rc"
fresh
rm "$state/release/$opencv"
echo 6 >"$state/late"
run mirror
check "the copy is never served: exit" 1 "$rc"
says "the copy is never served" "$opencv still not served after upload"

# A version bump that forgets the copy is told before anything is downloaded.
for f in $files; do
  for bump in 's/^ARG OPENCV_VERSION=.*/ARG OPENCV_VERSION=5.0.1/' 's/^ARG OPENCV_SHA256=.*/ARG OPENCV_SHA256=0/'; do
    fresh
    sed "$bump" "$tree/$f" >"$work/edited"
    cat "$work/edited" >"$tree/$f"
    run mirror
    check "$f, $bump: exit" 1 "$rc"
    check "$f, $bump: nothing asked for" "" "$(cat "$state/asked")"
    says "$f, $bump" "mirror-ort: $f fetches OpenCV"
  done
done

# The same for ONNX Runtime: a new archive needs its copy, and a copy that no
# build asks for any more leaves the list.
fresh
sed 's/linux-x64-gpu_cuda13-1.30.0/linux-x64-gpu_cuda13-1.31.0/' "$tree/cmake/Dependencies.cmake" >"$work/edited"
cat "$work/edited" >"$tree/cmake/Dependencies.cmake"
run mirror
check "a new ONNX Runtime: exit" 1 "$rc"
check "a new ONNX Runtime: nothing asked for" "" "$(cat "$state/asked")"
says "a new ONNX Runtime" "fetches onnxruntime-linux-x64-gpu_cuda13-1.31.0.tgz, not listed"
fresh
sed "s/$(sum_of "$state/release/$ort")/0/" "$tree/cmake/Dependencies.cmake" >"$work/edited"
cat "$work/edited" >"$tree/cmake/Dependencies.cmake"
run mirror
check "a checksum nobody pins: exit" 1 "$rc"
check "a checksum nobody pins: nothing asked for" "" "$(cat "$state/asked")"
says "a checksum nobody pins" "$ort sha256 $(sum_of "$state/release/$ort") is not pinned"

# The download of each Dockerfile, run as it stands there up to the checksum:
# this repository's copy, then upstream, and an error when neither has it.
build() {
  # build FILE: sets rc and asked, the addresses in their order
  sed -n '/^RUN for from in/,/sha256sum -c -/p' "$1" | sed -e 's/^RUN //' -e "s|/tmp/opencv.tar.gz\" . sha|$state/built\" \| sha|" \
    -e '$s/ \\$//' >"$work/step"
  : >"$state/asked"
  rm -f "$state/built"
  rc=0
  FAKE_STATE="$state" PATH="$bin:$PATH" OPENCV_VERSION=5.0.0 \
    OPENCV_SHA256="$(sum_of "$work/opencv")" sh "$work/step" >"$work/log" 2>&1 || rc=$?
  asked=$(tr '\n' ' ' <"$state/asked")
}
for f in $files; do
  fresh
  cp "$state/release/$opencv" "$work/opencv"
  build "$f"
  check "$f, both have it: exit" 0 "$rc"
  check "$f, both have it: asked" "$release/$opencv " "$asked"
  rm "$state/release/$opencv"
  build "$f"
  check "$f, only upstream has it: exit" 0 "$rc"
  check "$f, only upstream has it: asked" "$release/$opencv $upstream/5.0.0.tar.gz " "$asked"
  echo "other bytes" >"$state/upstream/5.0.0.tar.gz"
  build "$f"
  check "$f, other bytes: exit" 1 "$rc"
  rm "$state/upstream/5.0.0.tar.gz"
  build "$f"
  check "$f, nobody has it: exit" 22 "$rc"
done

[ "$fail" = 0 ] || exit 1
echo "mirror-archives-test: all cases passed"
