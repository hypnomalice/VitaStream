# VitaStream

Clean-room, MIT-licensed **asynchronous virtual filesystem (VFS), `.VPAK` indexed archives, LZ4 block codec, and memory-budgeted pin-safe LRU streaming cache** written in C11 for the PlayStation Vita (`VitaSDK`).

Built to eliminate storage/decompression hitches on the PS Vita's main render thread and keep streaming assets cleanly inside tight Vita RAM budgets.

## Features

- **Layered Priority VFS (`vstr_vfs_*`)**:
  - Mount multiple directories and `.vpak` archives with numeric priority ordering (e.g. `ux0:data/game/mods/` at priority `100` cleanly overrides `base.vpak` at priority `10` and `app0:` at `0`).
  - Case-insensitive normalized paths with O(log N) sorted FNV-1a 64-bit binary search inside `.vpak` packs and automatic CRC-32 verification.
- **Clean-Room LZ4 Block Codec (`vstr_lz4_*`)**:
  - Zero-dependency MIT LZ4 block compressor & strictly bounds-checked decompressor (handles overlapping RLE-style matches and rejects truncated/malformed streams safely).
- **Dedicated Priority Async I/O Worker (`vstr_async_*`)**:
  - Offloads file reads + LZ4 decompression + CRC checks onto a background `SceKernelThread` (POSIX `pthread` on host) with `CRITICAL` / `NORMAL` / `PREFETCH` priority queuing, cancellation, callbacks, and throughput telemetry.
- **Memory-Budgeted Pin-Safe LRU Cache (`vstr_cache_*`)**:
  - Hard byte-budget cap (e.g. `16 MiB` on PS Vita) with `acquire`/`release` pin refcounting so textures or geometry in use on the GPU are never evicted mid-frame.
- **PC Asset Packer (`tools/vstr_pack.py`)**:
  - Zero-dependency Python script to pack a directory tree into an indexed `.vpak` archive.

## Building

```sh
cmake -S . -B build \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
cmake --install build --prefix "$VITASDK/arm-vita-eabi"
```

## Host Unit Tests

```sh
gcc -std=c11 -O2 -Wall -Wextra -Werror -DVITASTREAM_HOST_ONLY -Iinclude \
  tests/test_vitastream.c src/vstr_lz4.c src/vstr_vfs.c src/vstr_async.c src/vstr_cache.c \
  -lpthread -lm -o /tmp/test_vitastream && /tmp/test_vitastream
```

## License

MIT — see [LICENSE](LICENSE).
