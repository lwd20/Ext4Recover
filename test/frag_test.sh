#!/bin/bash
# 익스텐트 트리 깊이가 1 이상(인덱스 블록)인 조각난 파일 복구 시험
T=/mnt/e/Ext4Recover/ext4recover
W=/root/e4frag; rm -rf $W; mkdir -p $W/mnt; cd $W
truncate -s 48M img; mkfs.ext4 -F -q -b 4096 -O ^flex_bg img; mount -o loop img mnt
i=0; while head -c 8192 /dev/urandom > mnt/f$i 2>/dev/null; do i=$((i+1)); done
sync; for j in $(seq 0 2 $i); do rm -f mnt/f$j; done; sync
head -c 3000000 /dev/urandom > want.bin
dd if=want.bin of=mnt/frag.bin bs=8192 oflag=direct status=none 2>/dev/null
cmp -n $(stat -c %s mnt/frag.bin) want.bin mnt/frag.bin >/dev/null && echo "written $(stat -c %s mnt/frag.bin) bytes"
cp mnt/frag.bin want.bin
sync; sleep 1
echo "depth/extents:"; debugfs -R "ex /frag.bin" img 2>/dev/null | head -4; debugfs -R "ex /frag.bin" img 2>/dev/null | wc -l
rm mnt/frag.bin; sync; umount mnt
rm -rf out; $T img --name frag --recover-all --out out | tail -3
[ "$(sha256sum < out/*_frag.bin)" = "$(sha256sum < want.bin)" ] && echo "  PASS  조각난 파일(인덱스 블록) 복구 일치" || echo "  FAIL  조각난 파일"
