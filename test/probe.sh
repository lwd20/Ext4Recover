#!/bin/bash
# ext4 에서 파일을 지우면 아이노드·저널에 무엇이 남는지 확인하는 실험
set -e
W=/root/e4probe; rm -rf $W; mkdir -p $W/mnt; cd $W
truncate -s 64M img
mkfs.ext4 -F -q -b 4096 img
mount -o loop img mnt
echo "hello ext4 recover" > mnt/small.txt
head -c 300000 /dev/urandom > mnt/big.bin
mkdir mnt/docs; echo "note in docs" > mnt/docs/note.txt
sync; sleep 1
INO_SMALL=$(stat -c %i mnt/small.txt); INO_BIG=$(stat -c %i mnt/big.bin); INO_NOTE=$(stat -c %i mnt/docs/note.txt)
echo "inodes small=$INO_SMALL big=$INO_BIG note=$INO_NOTE"
rm mnt/small.txt mnt/big.bin; rm -r mnt/docs
sync; umount mnt
echo "--- after delete: stat big"
debugfs -R "stat <$INO_BIG>" img 2>/dev/null | head -20
echo "--- journal"
debugfs -R "logdump" img 2>/dev/null | head -40
dumpe2fs -h img 2>/dev/null | grep -iE 'features|Journal (size|features)|Inode size|Block size'
