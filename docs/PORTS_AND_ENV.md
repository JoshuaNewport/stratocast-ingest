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

None are needed in normal operation. Each is `SC_` plus its deprecated
`MRMS_` name. The precipitation-type thresholds and weights are fixed in
`mrms/src/MrmsProcessor.cpp`.

| Variable | Meaning |
| --- | --- |
| `SC_MRMS_NCEP_ONLY` | Read MRMS and HRRR from NCEP/NOMADS HTTPS only, skipping the `noaa-mrms-pds` / `noaa-hrrr-bdp-pds` S3 buckets |
| `SC_MRMS_SKIP_HRRR` | Skip all HRRR fetching (precipitation type then uses MRMS and METARs only) |
| `SC_MRMS_SKIP_METAR` | Skip METAR votes and fact-checks |
