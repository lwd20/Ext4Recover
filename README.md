# Ext4Recover

A Linux command-line tool that finds and recovers deleted files on ext4 (and ext3/ext2) file systems.

- The source device is opened **read-only**.
- Recovered files can only be saved to a **different file system** than the source, so nothing still left on the source gets overwritten.
- A single C file with no dependencies. The release binary is statically linked and runs on any x86-64 Linux.

## Download

Get `ext4recover` from the [Releases](../../releases) page.

```sh
chmod +x ext4recover
```

## Usage

The tool reads the device directly, so run it with **sudo**. Running it with no arguments prints a short usage; `--help` shows every option.

<p align="center">
  <img width="900" alt="Recovering a deleted folder with Ext4Recover" src="https://github.com/user-attachments/assets/e30baf87-8e8f-49bc-b551-a0c3a48f31b7" />
  <br>
  <sub>Recovering a deleted folder and putting the files back</sub>
</p>

### Examples

```sh
# Give the full path of the deleted file: it is found and recovered in one step,
# then the tool offers to put it back where it was (owner, mode and times restored)
sudo ./ext4recover /home/me/test.txt

# Give a folder (existing or deleted): every deleted file under it is recovered with
# its folder structure, then the tool offers to put them all back
sudo ./ext4recover /home/me/docs

# Give a device or image: the list is shown and the tool asks which inode numbers to recover
sudo ./ext4recover /dev/sdb1

# Narrow the list by name and save to another disk
sudo ./ext4recover /dev/sdb1 --name .jpg --out /mnt/usb/recovered

# No location data left: scan free space for JPEG / PNG / PDF / ZIP files
sudo ./ext4recover /dev/sdb1 --carve --out /mnt/usb/recovered
```

Without `--out`, recovered files go to `/dev/shm/ext4recover` (a RAM disk, so it never overwrites the source, but it is cleared on reboot).

### Options

| Option | Description |
|---|---|
| `--out <folder>` | Where to save recovered files (must be on another file system) |
| `--name <text>` | Only files whose name contains this text (case-insensitive) |
| `--path <path>` | Only deleted files at this path inside the file system |
| `--recover <n>` | Recover these inode numbers without asking (comma-separated) |
| `--recover-all` | Recover every match without asking |
| `--carve` | Scan free blocks for JPEG, PNG, PDF and ZIP (also DOCX/XLSX) files |
| `--all` | Also list deleted inodes with no recoverable location data |
| `--limit <n>` | Max rows to list (default 200, 0 = all) |

Instead of a device you can also pass a raw image file (for example one made with `dd`).

## How it works

When ext4 deletes a file it sets the inode's size to zero and clears its extent tree, so unlike NTFS the deleted inode alone no longer says where the data was. The journal, however, usually still holds copies of the inode table blocks from before the deletion.

1. **Journal.** Ext4Recover reads every descriptor block in the journal (not only the latest transactions) and collects the copies of inode table blocks. For each inode that is deleted now, it takes the newest copy written before the deletion and restores the file's extents from it. This also works on a mounted file system right after a deletion, when the change exists only in the journal.
2. **Names.** File names come from directory blocks: live directories, deleted directories, slack space between directory entries, and directory blocks copied into the journal. Paths are rebuilt from the root, and deleted parent folders are marked in the list.
3. **Data.** File contents are read from the restored extents (including multi-level extent trees and legacy ext2/ext3 indirect blocks). Each block is checked against the current block bitmap; if another file has taken it since, the list shows how much was overwritten.
4. **Carving.** When the journal no longer has the inode, `--carve` scans free blocks for known file headers and follows each format to its end marker.

## Limitations

- Recovery depends on the journal still holding the old inode. On a busy file system the journal wraps around and old copies disappear, so run the tool as soon as possible after the deletion and avoid writing to that file system.
- Files deleted within about 30 seconds of being written may never have reached the disk (delayed allocation), so there is nothing to recover.
- On SSDs, TRIM (`discard` mount option or `fstrim`) can wipe freed blocks. When the recovered content is all zeros, the tool tells you so.
- Carving recovers only contiguous files and does not know the original names.
- Encrypted (fscrypt) directories are not supported.

## Building

```sh
./build.sh
```

This produces a statically linked `ext4recover` in the same folder (needs `gcc`).

## Testing

`test/run_tests.sh` creates ext4 images, writes and deletes several kinds of files, recovers them and compares SHA-256 hashes. It needs root for loop mounts.

```sh
sudo bash test/run_tests.sh
sudo bash test/frag_test.sh
```

## License

Copyright (c) 2026 Jylees. All rights reserved.

The source code is published for viewing only. Copying, modifying, redistributing, or commercial use requires prior written permission. See [LICENSE](LICENSE) for details.
