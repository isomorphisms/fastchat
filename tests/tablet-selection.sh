#!/bin/sh
# Synthetic eligibility only; fixture APK bytes are deliberately not installable.
set -eu
root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
sha=1111111111111111111111111111111111111111
mkdir -p "$tmp/paired/arm64-v8a/native"
{
  printf '%s\n' '# catfood-device-inventory-v1'
  printf 'meta\tdevice_id\ttest-device\tlocal-state\n'
  printf 'meta\tobserved_at\t2026-10-31T00:00:00Z\tclock\n'
  printf 'meta\ttarget\ttablet\tdetected\n'
  printf 'meta\tmodel\tTAB_P10\tgetprop\n'
  printf 'meta\tproduct\tTAB_P10_ROW\tgetprop\n'
  printf 'meta\tabi\tarm64-v8a\tgetprop\n'
  printf 'meta\tandroid_sdk\t35\tgetprop\n'
} > "$tmp/tablet.tsv"
{
  printf 'schema\tcatfood-android-build-plan-v1\n'
  printf 'source_sha\t%s\n' "$sha"
  printf 'requested_target\ttablet\n'
  printf 'package_id\torg.isomorphisms.fastchat.diskstreaming.arena\n'
  printf 'target\tdevice\tabi\tobligation\tacceptance\n'
  printf 'tablet\tTAB_P10\tarm64-v8a\trequired\tnot_run\n'
} > "$tmp/paired/android-plan-tablet.tsv"
native="$tmp/paired/arm64-v8a/native"
binding="$native/source-binding.tsv"
printf 'source_commit\t%s\nicky_lua_commit\t%s\nabi\tarm64-v8a\n' "$sha" 87306483cec50f8c750a22dda1d0742246fad756 > "$binding"
cp "$binding" "$tmp/binding"
mkdir -p "$tmp/lib/arm64-v8a"
library=lib/arm64-v8a/libfastchat.so
apk="$tmp/paired/fastchat-arm64-v8a.apk"
package_fixture() {
    # ELF64 header and build identity only. No machine code or signature.
    {
        printf '\177ELF\002\001\001'
        dd if=/dev/zero bs=9 count=1 2>/dev/null
        printf '\003\000%b\000\001\000\000\000' "$1"
        dd if=/dev/zero bs=28 count=1 2>/dev/null
        printf '\100\000\070\000\000\000\100\000\000\000\000\000'
        printf '%s\000' "$2"
    } > "$tmp/$library"
    (cd "$tmp" && zip -q "$apk" "$library" && sha256sum "$library") > "$native/native-digests.txt"
}
package_fixture '\0267' "$sha"  # EM_AARCH64 = 183
selector="$root/scripts/select-tablet-apk.sh"
if sh "$selector" "$tmp/absent.tsv" "$tmp/paired" "$sha" > "$tmp/out" 2> "$tmp/err"; then
    echo 'missing inventory accepted' >&2; exit 1
fi
grep -Fq 'device inventory unavailable' "$tmp/err"
sh "$selector" "$tmp/tablet.tsv" "$tmp/paired" "$sha" > "$tmp/out"
grep -Fx "$(printf 'status\tELIGIBLE_ONLY')" "$tmp/out"
grep -Fx "$(printf 'signer\tNOT_VERIFIED')" "$tmp/out"
grep -Fx "$(printf 'physical_install\tNOT_RUN')" "$tmp/out"
reject() {
    if sh "$selector" "$tmp/tablet.tsv" "$tmp/paired" "$sha" > "$tmp/out" 2> "$tmp/err"; then
        echo 'invalid tablet fixture accepted' >&2; exit 1
    fi
    test ! -s "$tmp/out"
    if [ "$#" -gt 0 ]; then grep -Fq "$1" "$tmp/err"; fi
}
for rows in '' 'abi\tarmeabi-v7a\n' 'abi\tarm64-v8a\nabi\tarmeabi-v7a\n' \
    'abi\tarm64-v8a\nabi\tarm64-v8a\n' 'abi\tarm64-v8a\tarmeabi-v7a\n'; do
    printf 'source_commit\t%s\n%b' "$sha" "$rows" > "$binding"
    reject 'native binding'
done
printf 'abi\tarm64-v8a\n' > "$binding"
reject 'native binding'
printf 'source_commit\t2222222222222222222222222222222222222222\nabi\tarm64-v8a\n' > "$binding"
reject 'native binding'
printf 'source_commit\t%s\nsource_commit\t%s\nabi\tarm64-v8a\n' "$sha" "$sha" > "$binding"
reject 'native binding'
cp "$tmp/binding" "$binding"
printf '%064d  native/libfastchat.so\n' 0 > "$native/native-digests.txt"
reject 'differs from native build'
package_fixture '\0076' "$sha"  # EM_X86_64 with ARM64 path and matching digest
reject 'not an ARM64 shared object'
package_fixture '\0267' 2222222222222222222222222222222222222222
reject 'lacks the bound source revision'
package_fixture '\0267' "$sha"
sh "$selector" "$tmp/tablet.tsv" "$tmp/paired" "$sha" > "$tmp/out"
mv "$apk" "$tmp/arm64.apk"
(cd "$tmp" && zip -q "$apk" binding)
reject 'exactly one ARM64 FastChat library'
mv "$tmp/arm64.apk" "$apk"
cp "$tmp/tablet.tsv" "$tmp/good.tsv"
sed 's/meta.target.tablet/meta.target.c67/' "$tmp/good.tsv" > "$tmp/tablet.tsv"
reject
sed 's/meta.abi.arm64-v8a/meta.abi.armeabi-v7a/' "$tmp/good.tsv" > "$tmp/tablet.tsv"
reject
sed 's/meta.android_sdk.35/meta.android_sdk.25/' "$tmp/good.tsv" > "$tmp/tablet.tsv"
reject
sed 's/TAB_P10/Unknown/g' "$tmp/good.tsv" > "$tmp/tablet.tsv"
reject
sed 's/detected/planned/' "$tmp/good.tsv" > "$tmp/tablet.tsv"
reject
cp "$tmp/good.tsv" "$tmp/tablet.tsv"
if sh "$selector" "$tmp/tablet.tsv" "$tmp/paired" 2222222222222222222222222222222222222222 > "$tmp/out" 2> "$tmp/err"; then
    echo 'different source revision accepted' >&2; exit 1
fi
sed 's/TAB_P10/MIRO_C67/g' "$tmp/paired/android-plan-tablet.tsv" > "$tmp/changed"
mv "$tmp/changed" "$tmp/paired/android-plan-tablet.tsv"
reject
sed 's/MIRO_C67/TAB_P10/g' "$tmp/paired/android-plan-tablet.tsv" > "$tmp/changed"
mv "$tmp/changed" "$tmp/paired/android-plan-tablet.tsv"
mv "$tmp/paired/fastchat-arm64-v8a.apk" "$tmp/paired/missing.apk"
reject
printf '%s\n' 'PASS TAB_P10 synthetic eligibility / source binding / no-device refusal; NOT a signed or physical APK test'
