#!/bin/sh
# 어느 리눅스에서나 돌도록 정적 링크로 빌드
cd "$(dirname "$0")"
gcc -O2 -Wall -Wextra -static -o ext4recover ext4recover.c && echo "빌드 완료: $(pwd)/ext4recover"
