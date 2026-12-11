# Ports, environment variables and data roots

## Ports

| Daemon | Port | Default bind | Flags |
| --- | --- | --- | --- |
| `stratocast-l2` admin API | 13480 | `127.0.0.1` | `--port`, `--admin-bind`, `--no-http` |
| `stratocast-l3` admin API | 13481 | `127.0.0.1` | `--port`, `--admin-bind`, `--no-http` |
| `stratocast-mrms` | none | - | - |

The admin APIs can change station lists and configuration, so they are only
reachable from the host unless `--admin-bind 0.0.0.0` (or another address) is
given. Before the merge both bound `0.0.0.0`.

## Data roots

| Daemon | Directory | `.owner` | Override |
| --- | --- | --- | --- |
| `stratocast-l2` | `$SC_DATA_ROOT/l2` | `l2` | `--data-dir` |
| `stratocast-l3` | `$SC_DATA_ROOT/l3` | `l3` | `--data-dir` |
| `stratocast-mrms` | `$SC_DATA_ROOT/mrms` | `mrms` | `--data-dir` |

| Variable | Default | Meaning |
| --- | --- | --- |
| `SC_DATA_ROOT` | `/srv/stratocast/data` | Parent of the three directories above |

How the parent is chosen, first match wins:

1. `--data-dir` on the command line (that daemon's own directory).
2. `$SC_DATA_ROOT`, if set. Used as given; if it cannot be created the
   daemon exits with an error instead of falling back.
3. `/srv/stratocast/data`, if this user can write it or create it.
4. `$XDG_DATA_HOME/stratocast-ingest`, by default `~/.local/share/stratocast-ingest`.

Each daemon logs the directory it picked and why at startup. The systemd
units set `SC_DATA_ROOT=/srv/stratocast/data` explicitly, so services never
fall back to a home directory.

A daemon refuses to start when its directory's `.owner` names another
daemon, when the directory is inside another daemon's directory, or when it
contains another daemon's directory up to two levels down.
`stratocast-l3` reads (never writes) the MRMS directory, set with
`--mrms-data-dir` (default `$SC_DATA_ROOT/mrms`).

Files kept inside each root: `index.db` (SQLite frame index), the
`STATION/PRODUCT/TIMESTAMP/*.RDA` tree, and for Level II `config.json` and
`state.json`. Level III keeps `level3_config.json` in its working directory.

## Environment variables

Every variable has a family prefix. The pre-merge name in the last column is
still read when the new one is unset, with a one-time deprecation warning on
stderr.

### Level II (`stratocast-l2`)

| Variable | Meaning | Deprecated name |
| --- | --- | --- |
| `SC_L2_MONITORED_STATIONS` | Comma-separated station IDs, or `ALL` / `*` (default `KTLX,KCRP,KEWX`) | `NEXRAD_MONITORED_STATIONS` |
| `SC_L2_THREADS` | Fetcher worker threads (`--threads` wins) | `NEXRAD_THREADS` |
| `SC_L2_BUFFER_COUNT` | Pre-allocated buffers (`--buffer-count` wins) | `NEXRAD_BUFFER_COUNT` |
| `SC_L2_BUFFER_SIZE_MB` | Buffer size in MB (`--buffer-size` wins) | `NEXRAD_BUFFER_SIZE_MB` |
| `SC_L2_DISCOVERY_THREADS` | S3 discovery threads | `NEXRAD_DISCOVERY_THREADS` |

`stratocast-l2` also defaults `AWS_METADATA_SERVICE_TIMEOUT=1` and
`AWS_METADATA_SERVICE_NUM_ATTEMPTS=1` (unless already set) so SDK start-up is
fast off EC2.

### Level III (`stratocast-l3`)

| Variable | Meaning | Deprecated name |
| --- | --- | --- |
| `SC_L3_MONITORED_STATIONS` | Comma-separated station IDs | `NEXRAD_MONITORED_STATIONS` |
| `SC_L3_SQS_QUEUE_URL` | Use SQS push discovery from this queue instead of S3 listing | `NEXRAD_SQS_QUEUE_URL` |
| `SC_L3_AWS_REGION` | Region of the SQS queue (default `us-east-1`) | `NEXRAD_AWS_REGION` |
| `SC_L3_SINGLE_SITE_PRECIP_TYPE` | `0` disables single-site precipitation type | `MRMS_SINGLE_SITE_PRECIP_TYPE` |
| `SC_L3_SINGLE_SITE_PRECIP_DRIFT` | `0` disables the steering-wind drift correction | `SINGLE_SITE_PRECIP_DRIFT` |
| `SC_L3_SAVE_RAW_LEVEL3` | Directory to copy raw digital storm-total products into (debugging; written outside the data root) | `SAVE_RAW_LEVEL3` |

SQS mode uses the standard AWS credential chain (`AWS_ACCESS_KEY_ID`, ...).

### MRMS (`stratocast-mrms`)

All are tuning and A/B switches; the default behaviour needs none of them.
Each is `SC_` plus its deprecated `MRMS_` name.

| Variable | Meaning |
| --- | --- |
| `SC_MRMS_VERBOSE` | Verbose logging |
| `SC_MRMS_NCEP_ONLY` | Read MRMS and HRRR profiles from NCEP/NOMADS HTTPS only, skipping the `noaa-mrms-pds` / `noaa-hrrr-bdp-pds` S3 buckets |
| `SC_MRMS_SKIP_HRRR` | Skip all HRRR fetching |
| `SC_MRMS_SKIP_HRRR_PROFILE` | Skip the HRRR pressure-level temperature profile |
| `SC_MRMS_SKIP_METAR` | Skip METAR present-weather votes |
| `SC_MRMS_HRRR_ONLY` | Keep only HRRR classes (same as `--hrrr-only`) |
| `SC_MRMS_HRRR_AUTHORITATIVE` | `0` restores the weighted-consensus baseline |
| `SC_MRMS_PRECIP_CONSENSUS` | `0` restores the MRMS/HRRR gated baseline |
| `SC_MRMS_HRRR_RAIN_FILL` | HRRR rain fills MRMS no-precip cells (default on) |
| `SC_MRMS_HRRR_SNOW_FILL` | Old snow-only HRRR fill (A/B) |
| `SC_MRMS_HRRR_RAIN_SNOW_FILL` | Old rain+snow HRRR fill (A/B) |
| `SC_MRMS_HRRR_SNOW_FILL_ONLY` | `0` restores the snow-correction relabelling path |
| `SC_MRMS_HRRR_SNOW_CORRECTION` | `0`/`off` disables the HRRR snow correction |
| `SC_MRMS_HRRR_SNOW_TW_MAX_C` | Wet-bulb ceiling for HRRR snow (°C) |
| `SC_MRMS_HRRR_SNOW_WARMNOSE_MAX_C` | Warm-nose ceiling for HRRR snow (°C) |
| `SC_MRMS_HRRR_AUTHORITATIVE_SNOW_BLOCK_MIN` | Minimum block for authoritative HRRR snow |
| `SC_MRMS_HRRR_AUTH_COVERAGE_CELLS` | Coverage radius (cells) for authoritative HRRR |
| `SC_MRMS_CONSENSUS_SNOW_SUPPORT_CELLS` | Radius for the snow-support bonus (default 25) |
| `SC_MRMS_CONSENSUS_SNOW_SUPPORT_MIN_CELLS` | Supporting cells needed for the bonus (default 200) |
| `SC_MRMS_METAR_ELEVATION_MATCH_M` | Max station/terrain height gap for the METAR temperature check (default 300) |
| `SC_MRMS_METAR_FACTCHECK_MAX_CELLS` | Radius of the METAR fact-check |
| `SC_MRMS_PRECIP_2X2_SNOW` | `0` disables snow recovery when downsampling the precip grid |
| `SC_MRMS_HRRR_PROFILE_FILL_CELLS` | Fill MRMS cells without HRRR temperature/terrain from the nearest HRRR cell within this many cells (default 4, `0` disables) |
| `SC_MRMS_PROFILE_TERRAIN` | `0` disables masking of underground HRRR pressure levels in the precip-type gate |
| `SC_MRMS_PROFILE_ABOVE_GROUND_MARGIN_M` | Height a pressure level must clear the HRRR terrain by to count as above ground (default 150) |

See the comments in `mrms/src/MrmsProcessor.cpp` for the exact semantics.
