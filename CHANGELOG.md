# Changelog

## 1.0.0 - 2026-12-27
- Initial clean-room MIT release of VitaStream:
  - Layered priority VFS supporting directories and `.vpak` indexed archives with CRC-32 validation.
  - Clean-room LZ4 block compressor and strictly bounds-checked decompressor.
  - Dedicated background priority async I/O & decompression worker (`SceKernelThread` / `pthread`).
  - Memory-budgeted pin-safe LRU streaming cache with hit/miss/eviction telemetry.
  - `tools/vstr_pack.py`, host `-Werror` unit test suite, and GitHub Actions CI.
