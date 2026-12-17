#!/bin/bash
# Ext4Recover 시험: 실제 ext4 이미지에 파일을 만들고 지운 뒤 복구해서 해시를 비교한다.
# WSL/리눅스에서 root 로 실행: sudo bash run_tests.sh
set -u
T=$(cd "$(dirname "$0")/.." && pwd)/ext4recover
W=/root/e4test; rm -rf $W; mkdir -p $W/mnt $W/orig
cd $W
PASS=0; FAILN=0
ok()   { echo "  PASS  $1"; PASS=$((PASS+1)); }
bad()  { echo "  FAIL  $1"; FAILN=$((FAILN+1)); }
check(){ if [ "$1" = "$2" ]; then ok "$3"; else bad "$3 ($1 != $2)"; fi; }

# ---------- 시험용 파일 만들기 ----------
python3 - <<'PY'
import os, random, zipfile, struct, zlib
random.seed(7)
o = "/root/e4test/orig"
# JPEG: 머리 + 표 몇 개 + 엔트로피 데이터(FF 뒤에는 00 을 넣음) + 끝 표식
ent = bytearray()
for _ in range(200000):
    b = random.randrange(256); ent.append(b)
    if b == 0xFF: ent.append(0)
jpg = b"\xFF\xD8" + b"\xFF\xE0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00" \
    + b"\xFF\xDB\x00\x43\x00" + bytes(range(64)) + b"\xFF\xDA\x00\x08\x01\x01\x00\x00\x3F\x00" + bytes(ent) + b"\xFF\xD9"
open(f"{o}/photo.jpg", "wb").write(jpg)
# PNG
def chunk(t, d): return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
raw = bytes(random.randrange(256) for _ in range(90000))
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 100, 300, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
open(f"{o}/image.png", "wb").write(png)
# PDF
pdf = b"%PDF-1.4\n" + b"1 0 obj\n<< /Type /Catalog >>\nendobj\n" + bytes(random.randrange(32, 127) for _ in range(30000)) + b"\ntrailer\n<<>>\n%%EOF\n"
open(f"{o}/report.pdf", "wb").write(pdf)
# ZIP (docx 같은 문서도 이 형식)
with zipfile.ZipFile(f"{o}/archive.zip", "w") as z:
    for i in range(5): z.writestr(f"f{i}.txt", os.urandom(20000).hex())
open(f"{o}/small.txt", "w").write("hello ext4 recover\n")
open(f"{o}/note.txt", "w").write("note inside a deleted folder\n")
open(f"{o}/deep.txt", "w").write("deep path file\n" * 100)
open(f"{o}/big.bin", "wb").write(os.urandom(6 * 1024 * 1024))
PY

# ---------- 이미지 만들고 파일 넣기 ----------
truncate -s 256M img
mkfs.ext4 -F -q -b 4096 img
mount -o loop img mnt
mkdir -p mnt/docs mnt/a/b/c mnt/keep
cp orig/small.txt orig/photo.jpg orig/image.png orig/report.pdf orig/archive.zip orig/big.bin mnt/
cp orig/note.txt mnt/docs/
cp orig/deep.txt mnt/a/b/c/
echo "still here" > mnt/keep/alive.txt
# 조각난 파일: 다른 파일과 번갈아 쓰게 해서 익스텐트가 4개를 넘게(인덱스 블록 생성) 만든다
# 빈 공간을 작은 파일로 채운 뒤 하나 건너 하나씩 지워 구멍을 만들고, 그 구멍에 쓰게 한다
for i in $(seq 1 400); do head -c 32768 /dev/zero > mnt/keep/hole$i; done; sync
for i in $(seq 1 2 400); do rm mnt/keep/hole$i; done; sync
head -c 600000 /dev/urandom > orig/frag.dat
dd if=orig/frag.dat of=mnt/frag.dat bs=32768 oflag=direct status=none
for i in $(seq 1 12); do head -c 16384 /dev/urandom > mnt/keep/filler$i; done
sync; sleep 1
debugfs -R "stat /frag.dat" img 2>/dev/null | grep -E "EXTENTS|^\(ETB" -A2 | head -4
rm mnt/small.txt mnt/photo.jpg mnt/image.png mnt/report.pdf mnt/archive.zip mnt/big.bin mnt/frag.dat mnt/a/b/c/deep.txt
rm -r mnt/docs
sync; umount mnt

echo "=== 1. 목록"
$T img --limit 0 | tail -n +9
LIST=$($T img --limit 0)
for f in small.txt photo.jpg image.png report.pdf archive.zip big.bin frag.dat; do
  echo "$LIST" | grep -q "/$f" && ok "목록에 /$f" || bad "목록에 /$f 없음"
done
echo "$LIST" | grep -q "/docs(deleted dir)/note.txt" && ok "지운 폴더 안 파일 경로" || bad "지운 폴더 안 파일 경로"
echo "$LIST" | grep -q "/a/b/c/deep.txt" && ok "깊은 경로" || bad "깊은 경로"
echo "$LIST" | grep -q "alive.txt" && bad "살아 있는 파일이 목록에 나옴" || ok "살아 있는 파일 제외"

echo "=== 2. 전부 복구 + 해시 비교"
rm -rf /root/out; $T img --recover-all --out /root/out > /root/out.log; tail -3 /root/out.log
for f in small.txt photo.jpg image.png report.pdf archive.zip big.bin frag.dat note.txt deep.txt; do
  r=$(ls /root/out/*_"$f" 2>/dev/null | head -1)
  [ -n "$r" ] && check "$(sha256sum < "$r")" "$(sha256sum < orig/$f)" "복구 내용 일치 $f" || bad "복구 파일 없음 $f"
done

echo "=== 3. 필터"
$T img --name .JPG | grep -q photo.jpg && ok "--name 대소문자 무시" || bad "--name"
$T img --path /a/b/c/deep.txt | grep -q deep.txt && ok "--path 정확히 일치" || bad "--path"
$T img --path /wrong/deep.txt | grep -q "same name" && ok "틀린 폴더면 같은 이름 제안" || bad "틀린 폴더 제안"
rm -rf /root/out2; $T img --path /wrong/deep.txt --out /root/out2 >/dev/null; [ -z "$(ls /root/out2 2>/dev/null)" ] && ok "틀린 경로는 자동 복구 안 함" || bad "틀린 경로 자동 복구됨"

echo "=== 4. 번호로 복구, 없는 번호"
INO=$(echo "$LIST" | grep "/photo.jpg" | awk '{print $1}' | sed 's/\x1b\[[0-9;]*m//g')
rm -rf /root/out3; $T img --recover "$INO,99999" --out /root/out3 | tail -4
check "$(sha256sum < /root/out3/${INO}_photo.jpg)" "$(sha256sum < orig/photo.jpg)" "--recover 번호"

echo "=== 5. 카빙"
rm -rf /root/carve; $T img --carve --out /root/carve | tail -8
for ext in jpg png pdf zip; do
  src=$(ls orig/*.$ext); hit=0
  for c in /root/carve/*.$ext; do [ "$(sha256sum < "$c")" = "$(sha256sum < "$src")" ] && hit=1; done
  [ $hit = 1 ] && ok "카빙 $ext 일치" || bad "카빙 $ext"
done

echo "=== 6. 지운 파일 경로로 바로 복구 (마운트된 상태)"
mount -o loop img mnt
LOOP=$(findmnt -n -o SOURCE mnt)
echo "path mode test" > mnt/keep/gone.txt; cp mnt/keep/gone.txt orig/gone.txt; sync; sleep 6
rm mnt/keep/gone.txt; sync; sleep 6
rm -rf /root/out4; $T $W/mnt/keep/gone.txt --out /root/out4 | tail -4
r=$(ls /root/out4/*_gone.txt 2>/dev/null | head -1)
[ -n "$r" ] && check "$(sha256sum < "$r")" "$(sha256sum < orig/gone.txt)" "경로 모드 복구" || bad "경로 모드 복구 안 됨"

echo "=== 6-1. --out 없이 경로 모드 (자동 저장 + 원래 자리 되돌리기)"
echo "auto save test" > mnt/keep/gone2.txt; chown 1234:2345 mnt/keep/gone2.txt; chmod 640 mnt/keep/gone2.txt
cp mnt/keep/gone2.txt orig/gone2.txt; sync; sleep 6
rm mnt/keep/gone2.txt; sync; sleep 6
rm -rf /dev/shm/ext4recover
printf 'y\n' | script -qec "$T $W/mnt/keep/gone2.txt" /dev/null | sed 's/\x1b\[[0-9;]*m//g' | tail -6
r=$(ls /dev/shm/ext4recover/*_gone2.txt 2>/dev/null | head -1)
[ -n "$r" ] && check "$(sha256sum < "$r")" "$(sha256sum < orig/gone2.txt)" "자동 저장 위치(/dev/shm)" || bad "자동 저장 안 됨"
[ -f mnt/keep/gone2.txt ] && check "$(sha256sum < mnt/keep/gone2.txt)" "$(sha256sum < orig/gone2.txt)" "원래 자리 되돌리기" || bad "원래 자리 되돌리기 안 됨"
check "$(stat -c '%u:%g %a' mnt/keep/gone2.txt 2>/dev/null)" "1234:2345 640" "소유자와 권한 되살림"

echo "=== 6-2. 목록에서 번호 골라 복구 (대화형)"
INO2=$(echo "$LIST" | grep "/report.pdf" | awk '{print $1}' | sed 's/\x1b\[[0-9;]*m//g')
umount mnt
rm -rf /dev/shm/ext4recover
printf '%s\n' "$INO2" | script -qec "$T $W/img --name report" /dev/null | sed 's/\x1b\[[0-9;]*m//g' | tail -4
r=$(ls /dev/shm/ext4recover/*_report.pdf 2>/dev/null | head -1)
[ -n "$r" ] && check "$(sha256sum < "$r")" "$(sha256sum < orig/report.pdf)" "번호 입력으로 복구" || bad "번호 입력 복구 안 됨"
rm -rf /dev/shm/ext4recover
mount -o loop img mnt
LOOP=$(findmnt -n -o SOURCE mnt)

echo "=== 6-3. 폴더 지정 재귀 복구 (살아 있는 폴더 + 지운 하위 폴더)"
mkdir -p mnt/proj/src/lib mnt/proj/doc
echo "main code" > mnt/proj/src/main.c; head -c 50000 /dev/urandom > mnt/proj/src/lib/util.bin
echo "readme" > mnt/proj/doc/readme.txt; echo "keep me" > mnt/proj/live.txt
chown -R 1234:2345 mnt/proj
mkdir -p orig/proj; cp -a mnt/proj/. orig/proj/; sync; sleep 6
rm -r mnt/proj/src mnt/proj/doc/readme.txt; sync; sleep 6
rm -rf /dev/shm/ext4recover
printf 'y\n' | script -qec "$T $W/mnt/proj" /dev/null | sed 's/\x1b\[[0-9;]*m//g' | grep -E "Folder mode|Saved|Put back"
for f in src/main.c src/lib/util.bin doc/readme.txt; do
  r=/dev/shm/ext4recover/proj/$f
  [ -f "$r" ] && check "$(sha256sum < "$r")" "$(sha256sum < orig/proj/$f)" "폴더 구조 유지 복구 $f" || bad "폴더 복구 없음 $f"
  [ -f mnt/proj/$f ] && check "$(sha256sum < mnt/proj/$f)" "$(sha256sum < orig/proj/$f)" "원래 자리 되돌리기 $f" || bad "원래 자리 없음 $f"
done
check "$(stat -c '%u:%g' mnt/proj/src/lib 2>/dev/null)" "1234:2345" "다시 만든 하위 폴더 소유자"
[ -f /dev/shm/ext4recover/proj/live.txt ] && bad "살아 있는 파일까지 복구됨" || ok "살아 있는 파일은 제외"

echo "=== 7. 같은 파일 시스템에 저장 거부"
$T "$LOOP" --recover-all --out $W/mnt/keep/rec 2>&1 | grep -q "same file system" && ok "같은 파일 시스템 거부" || bad "같은 파일 시스템 거부 안 됨"
[ -d $W/mnt/keep/rec ] && rmdir $W/mnt/keep/rec
umount mnt

echo "=== 8. 도움말"
$T 2>&1 | grep -q "ext4recover --help" && ok "그냥 실행하면 짧은 사용법" || bad "짧은 사용법"
[ "$($T 2>&1 | wc -l)" -lt 10 ] && ok "짧은 사용법은 10줄 미만" || bad "짧은 사용법이 김"
$T --help | grep -q -- "--recover-all" && ok "--help 에 전체 옵션" || bad "--help"

echo "=== 9. 오류 처리"
head -c 4M /dev/zero > notext4.img
$T notext4.img 2>&1 | grep -q "Not an ext2/3/4 file system" && ok "ext4 아님 감지" || bad "ext4 아님"
$T img --carve 2>&1 | grep -q "\-\-out" && ok "--carve 에 --out 필요" || bad "--carve --out"
$T img --bogus 2>&1 | grep -q "Unknown option" && ok "알 수 없는 옵션" || bad "옵션 오류"
su nobody -s /bin/sh -c "$T $W/img" 2>&1 | grep -q "Permission denied" && ok "권한 없음 안내" || bad "권한 없음"

echo
echo "결과: PASS $PASS / FAIL $FAILN"
