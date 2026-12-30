#!/bin/sh
# Host test suite for the NTFS driver. Needs gcc, mkntfs and the ntfs-3g
# userspace tools (ntfsls, ntfscat, ntfsfix, ntfsresize, ntfscp, ntfsinfo).
#   test/run.sh [workdir]
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
W=${1:-/tmp/ntfs-test}
mkdir -p "$W"
BIN="$W/ntfs_test"
gcc -std=c11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"$HERE/../include" -I"$HERE/../src" "$HERE/ntfs_test.c" "$HERE"/../src/*.c -o "$BIN" \
    -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free || exit 1
FAILS=0
fail() { echo "FAIL: $*"; FAILS=$((FAILS + 1)); }

# Compare an image with an expected tree using ntfs-3g's own reader.
check_with_ntfs3g() {
    img=$1; exp=$2
    n=0; bad=0
    while IFS="$(printf '\t')" read -r kind path; do
        n=$((n + 1))
        if [ "$kind" = F ]; then
            if ! ntfscat -f "$img" "$path" 2>/dev/null | cmp -s - "$exp$path"; then
                bad=$((bad + 1)); [ $bad -le 5 ] && echo "  ntfscat mismatch: $path"
            fi
        else
            # entries of this directory as seen by ntfsls
            ntfsls -f -p "$path" "$img" 2>/dev/null | grep -v '^\.\.\?$' | sort > "$W/ls.got"
            ( cd "$exp$path" && ls -A ) | sort > "$W/ls.want"
            if ! cmp -s "$W/ls.got" "$W/ls.want"; then
                bad=$((bad + 1)); [ $bad -le 5 ] && { echo "  ntfsls mismatch: $path"; diff "$W/ls.want" "$W/ls.got" | head -5; }
            fi
        fi
    done < "$exp.list"
    ntfsls -f -p / "$img" 2>/dev/null | grep -v '^\.\.\?$' | sort > "$W/ls.got"
    ( cd "$exp" && ls -A ) | sort > "$W/ls.want"
    cmp -s "$W/ls.got" "$W/ls.want" || { bad=$((bad + 1)); echo "  ntfsls mismatch: /"; diff "$W/ls.want" "$W/ls.got" | head -5; }
    echo "  ntfs-3g view: $n objects checked, $bad mismatches"
    [ $bad -eq 0 ] || fail "ntfs-3g view of $img"
    out=$(ntfsfix -n "$img" 2>&1); echo "$out" | grep -qi "error\|corrupt\|inconsisten" && { echo "$out"; fail "ntfsfix $img"; }
    # ntfsresize --info walks every MFT record and recounts the cluster
    # bitmap ("Checking filesystem consistency", "Accounting clusters").
    out=$(ntfsresize -f -i "$img" 2>&1); rc=$?
    if [ $rc -ne 0 ] || ! echo "$out" | grep -q "Accounting clusters" || echo "$out" | grep -qi "error\|failed\|inconsisten"; then
        echo "$out" | tail -8; fail "ntfsresize consistency $img"
    else
        echo "  ntfsresize: consistency + cluster accounting ok"
    fi
    "$BIN" fsck "$img" | grep -v RESULT || fail "fsck $img"
}

for cs in 512 1024 4096 65536; do
    img="$W/scripted_$cs.img"
    rm -f "$img"; truncate -s 256M "$img"
    mkntfs -F -Q -q -c $cs "$img" >/dev/null 2>&1 || { fail "mkntfs $cs"; continue; }
    echo "== scripted, cluster $cs"
    "$BIN" scripted "$img" "$W/exp_s$cs" || fail "scripted $cs"
    check_with_ntfs3g "$img" "$W/exp_s$cs"
done

for seed in 1 2 3; do
    cs=$(echo "512 4096 2048" | cut -d' ' -f$seed)
    img="$W/random_$seed.img"
    rm -f "$img"; truncate -s 384M "$img"
    mkntfs -F -Q -q -c $cs "$img" >/dev/null 2>&1
    echo "== random seed $seed, cluster $cs"
    "$BIN" random "$img" "$W/exp_r$seed" $seed 3000 || fail "random $seed"
    check_with_ntfs3g "$img" "$W/exp_r$seed"
done

for seed in 1 2; do
    cs=$(echo "4096 512" | cut -d' ' -f$seed)
    img="$W/bigdir_$seed.img"
    rm -f "$img"; truncate -s 128M "$img"
    mkntfs -F -Q -q -c $cs "$img" >/dev/null 2>&1
    echo "== big directory churn seed $seed, cluster $cs"
    "$BIN" bigdir "$img" "$W/exp_b$seed" $seed 12000 || fail "bigdir $seed"
    check_with_ntfs3g "$img" "$W/exp_b$seed"
done

echo "== file with \$ATTRIBUTE_LIST and extension records"
img="$W/alist.img"; rm -f "$img"; truncate -s 64M "$img"; mkntfs -F -Q -q -c 512 "$img" >/dev/null 2>&1
"$BIN" alist-build "$img" "$W/exp_al" | grep -v "^  verify" || fail "alist-build"
check_with_ntfs3g "$img" "$W/exp_al"                       # ntfs-3g is the oracle for the layout
ntfsinfo -f -v -F /alist.bin "$img" 2>/dev/null | grep -c "ATTRIBUTE_LIST" | sed 's/^/  ntfsinfo $ATTRIBUTE_LIST mentions: /'
"$BIN" alist-use "$img" "$W/exp_al" "$W/exp_al2" || fail "alist-use"
check_with_ntfs3g "$img" "$W/exp_al2"
"$BIN" alist-delete "$img" || fail "alist-delete"
"$BIN" fsck "$img" | grep -v RESULT || fail "fsck after deleting the multi-extent file"

echo "== safety (read-only fallbacks)"
img="$W/safety.img"; rm -f "$img"; truncate -s 64M "$img"; mkntfs -F -Q -q "$img" >/dev/null 2>&1
"$BIN" safety "$img" || fail safety

echo "== image written by ntfs-3g (fragmented + sparse files)"
img="$W/foreign.img"; src="$W/foreign_src"
rm -rf "$img" "$src"; mkdir -p "$src"
truncate -s 64M "$img"; mkntfs -F -Q -q -c 1024 "$img" >/dev/null 2>&1
inode_of() { ntfsls -f -i -p / "$img" 2>/dev/null | awk -v n="$1" '$2 == n { print $1 }'; }
i=0
while [ $i -lt 60 ]; do
    head -c $((3000 + i * 97)) /dev/urandom > "$src/f$i.dat"
    ntfscp -f "$img" "$src/f$i.dat" "/f$i.dat" >/dev/null 2>&1 || fail "ntfscp f$i"
    i=$((i + 1))
done
# fill the volume (ntfs-3g keeps its MFT zone free) with chunk files, then
# punch holes: the next file has to be fragmented
nf=0
nbig=0
for sz in 262144 16384; do
    [ $sz -eq 16384 ] && nbig=$nf
    head -c $sz /dev/urandom > "$W/chunk"
    while ntfscp -f "$img" "$W/chunk" "/fill$nf.bin" >/dev/null 2>&1; do
        cp "$W/chunk" "$src/fill$nf.bin"; nf=$((nf + 1))
    done
    # a failed copy may leave an empty or partial file behind
    ino=$(inode_of "fill$nf.bin"); [ -n "$ino" ] && { ntfstruncate -f "$img" "$ino" 0 >/dev/null 2>&1; : > "$src/fill$nf.bin"; nf=$((nf + 1)); }
done
echo "  filled the volume with $nf chunk files"
i=0
while [ $i -lt 60 ]; do
    ntfstruncate -f "$img" "$(inode_of f$i.dat)" 0 >/dev/null 2>&1 || fail "ntfstruncate f$i"
    : > "$src/f$i.dat"
    i=$((i + 2))
done
# every 8th 256 KiB chunk becomes a hole; 700 KiB then need several of them
i=1
while [ $i -lt $nbig ]; do
    ntfstruncate -f "$img" "$(inode_of fill$i.bin)" 0 >/dev/null 2>&1; : > "$src/fill$i.bin"
    i=$((i + 8))
done
head -c 700000 /dev/urandom > "$src/fragmented.bin"
ntfscp -f "$img" "$src/fragmented.bin" /fragmented.bin >/dev/null 2>&1 || fail "ntfscp fragmented"
ntfsinfo -f -v -i "$(inode_of fragmented.bin)" "$img" 2>/dev/null | grep "Total runs" | sed 's/^/  fragmented.bin: /'
# give the space back so later writes have room
i=0
while [ $i -lt $nf ]; do
    [ $((i % 3)) -eq 0 ] && { ntfstruncate -f "$img" "$(inode_of fill$i.bin)" 0 >/dev/null 2>&1; : > "$src/fill$i.bin"; }
    i=$((i + 1))
done
# sparse: extend a file with ntfstruncate (creates a hole)
head -c 5000 /dev/urandom > "$src/sparse.bin"
ntfscp -f "$img" "$src/sparse.bin" /sparse.bin >/dev/null 2>&1
ntfstruncate -f "$img" "$(inode_of sparse.bin)" 3000000 >/dev/null 2>&1 && truncate -s 3000000 "$src/sparse.bin"
ntfsinfo -f -v -i "$(inode_of sparse.bin)" "$img" 2>/dev/null | grep -E "File attributes|Total runs" | sed 's/^/  sparse.bin: /'
"$BIN" readtree "$img" "$src" || fail "readtree"
"$BIN" modify "$img" "$src" "$W/exp_foreign" || fail "modify foreign"
check_with_ntfs3g "$img" "$W/exp_foreign"

echo
[ $FAILS -eq 0 ] && echo "ALL TESTS PASSED" || echo "$FAILS FAILURES"
exit $FAILS
