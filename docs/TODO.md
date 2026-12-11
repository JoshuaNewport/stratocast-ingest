# Open items

Known follow-ups, deliberately left out of earlier passes so that those
changes did not alter output.

## Components still kept per family

Shared today: ThreadPool, BufferPool, the gzip helpers, AtomicFile and
WebServer in `sci_core`; SDK lifetime, S3 clients, listings and downloads in
`sci_aws`. These still exist once per family because the copies differ in
behaviour or interface:

- **FrameStorageManager** (`sci::l2` / `sci::l3`): different index schemas
  (`levelii_frames` via `DatabaseUtils` vs `frames` with prepared
  statements), different async writer and cleanup models (filesystem walk vs
  index-driven).
- **BackgroundFrameFetcher**: both use `sci_aws` for S3 I/O, but Level II
  scans per station/day while Level III adds cadence-adaptive polling, SQS
  discovery and single-site precip type.
- **AdminAPI / AdminServer**: different routes and parameter extraction
  (handled today by `WebServer::ParamMode`).
- **TerminalUI**, **Version.h**, Level II `DatabaseUtils` vs Level III
  `ProductDatabase`.

## Atomic writes

- Level III `FrameStorageManager` still writes regular and volumetric
  `.RDA` frames, and feature frames via `RdaWriter::WriteFeature`, in place
  with `std::ofstream`. Only the precipitation-type writer uses
  `sci::core::atomic_publish`.
- MRMS has its own temp-file-and-rename code; switch it to
  `sci::core::atomic_publish`.
- Level II `config.json` / `state.json` are written in place after
  `std::system("mkdir -p ...")` (whose return value is ignored).

## Data-root split follow-ups

- Level III and MRMS used to share one directory and one `index.db`.
  Anything that serves MRMS frames to the client must now read
  `$SC_DATA_ROOT/mrms` (its own `index.db`) as well as `$SC_DATA_ROOT/l3`.
- Existing data under the old hard-coded directory has to be moved (MRMS
  pseudo-station `MRMS/` into the MRMS root, the rest into the Level III
  root) or left to age out.
- `level3_config.json` still lives in the working directory rather than in
  the Level III data root.
- The nested-root check searches two directory levels; deeper nesting is
  not detected.

## Build and layout

- `sci_l3` bundles the SQS client with the RDA reader/writer. MRMS now uses
  `sci_aws` directly, so the AWS SDK is a hard dependency anyway, but the RDA
  format code would still be cleaner as its own small library.
- MRMS still uses curl for the HRRR surface subset (NOMADS `filter_hrrr_sub`
  has no S3 equivalent), METARs and the NCEP/NOMADS fallbacks.
- `stratocast-l3` renders its terminal UI every 500 ms even when stdout is
  not a terminal (journald); Level II already checks `isatty`.
- `stratocast-l3`'s `main.cpp` defines its signal handler inside
  `sci::l3`; move app-local helpers into an anonymous namespace.
- Pre-existing warnings: ignored `system()` results in Level II
  `BackgroundFrameFetcher.cpp`, `snprintf` truncation warnings in
  `MrmsProcessor.cpp`.

## Tests

- No Level III or MRMS tests exist (`tests/aws` only covers `sci_aws` offline). Add an `l3-convert` regression test
  once a small set of Level III sample products is tracked.
- Level II `FrameStorageManager::has_timestamp_product` builds SQL by string
  concatenation; switch to a prepared statement.
