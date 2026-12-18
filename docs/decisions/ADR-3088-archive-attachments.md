# ADR-3088: An attached archive is unpacked into references/<name>/

Status: accepted

## Decision

- Create's Attach and a drop take .zip, .tar, .tar.gz/.tgz, .tar.bz2/.tbz2, .7z and .rar. The archive is copied into
  `references/` and unpacked from that copy into `references/<archive name>/` (`-2`, `-3`... when taken), off the main
  thread; the chip reads "(unpacking)" and Send waits for it. The orchestrator is told the archive, the folder and the
  first 40 files. Removing the chip removes both.
- The reader is the system's libarchive (`/usr/lib/libarchive.2.dylib`, 3.7.4 here; the SDK ships its .tbd but no
  header, so `assets/archive_extract.cpp` declares the calls it makes). Nothing new is downloaded. Only the reader the
  extension names is enabled.
- Untrusted input rules: an absolute path, a drive letter or a `..` component refuses the whole archive; symbolic links,
  hard links, devices, FIFOs and sockets are skipped; a password-protected entry refuses it; files are written 0644 and
  folders 0755 with O_NOFOLLOW|O_EXCL; names are NFC with control characters and `:` replaced, `__MACOSX/`, `._*` and
  `.DS_Store` dropped; names equal under case folding or Unicode normalisation are both kept, the later renamed `-2`.
- Limits, counted on bytes written (not on headers): 4 GiB in all, 2 GiB per file, 10,000 entries, 32 folders deep,
  255-byte names, and 200:1 unpacked-to-archive once past 32 MiB. Going over any refuses the archive.
- It unpacks into a hidden temporary folder beside the destination and is moved into place with `renamex_np(...,
  RENAME_EXCL)` only when everything succeeded: a refusal leaves no folder and no archive copy.
