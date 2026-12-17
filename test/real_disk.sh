#!/bin/bash
# WSL 의 실제 루트 디스크(마운트된 채)에서 읽기 전용으로 목록만 뽑아 본다
DEV=$(findmnt -n -o SOURCE /); echo "root device: $DEV ($(lsblk -no SIZE $DEV))"
echo "real deleted file" > /root/realgone.txt; sync; sleep 6; rm /root/realgone.txt; sync; sleep 6
time /mnt/e/Ext4Recover/ext4recover /root/realgone.txt | tail -5
