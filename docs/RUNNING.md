# Running the daemons and tools

| Binary | Former name | Role |
| --- | --- | --- |
| `stratocast-l2` | `nexrad_pipeline` | Level II daemon: polls the public NEXRAD Level II bucket, writes tilt and volumetric `.RDA` |
| `stratocast-l3` | `level3_pipeline` | Level III daemon: polls `unidata-nexrad-level3` (S3 listing or SQS), writes `.RDA` |
| `stratocast-mrms` | `mrms_processor` | MRMS daemon: fetches MRMS GRIB2 (+ HRRR/METAR for precip type), writes the `MRMS` pseudo-station |
| `l2-convert` | `process_to_volumetric` | Convert one Level II volume to `.RDA` under `./data` |
| `l3-convert` | `process_level3` | Convert Level III files to `.RDA` under an output directory |

After a build all five are in `build/<preset>/bin/`, for example
`build/release/bin/stratocast-l2`; after `cmake --install` they are in
`<prefix>/bin/`.

Configuration priority for every daemon: command line, then environment,
then built-in defaults. Ports, environment variables and data roots are
listed in [PORTS_AND_ENV.md](./PORTS_AND_ENV.md).

## Data directories

Each daemon owns one directory and nothing else:

| Daemon | Default directory | Override |
| --- | --- | --- |
| `stratocast-l2` | `$SC_DATA_ROOT/l2` | `--data-dir` |
| `stratocast-l3` | `$SC_DATA_ROOT/l3` | `--data-dir` |
| `stratocast-mrms` | `$SC_DATA_ROOT/mrms` | `--data-dir` |

Without `SC_DATA_ROOT` the root is `/srv/stratocast/data` when you can
write it, otherwise `~/.local/share/stratocast-ingest`; the startup log says which
one and why (full order in [PORTS_AND_ENV.md](./PORTS_AND_ENV.md#data-roots)).
To run as yourself against a specific folder:

```bash
SC_DATA_ROOT=~/stratocast-data build/release/bin/stratocast-l3
```

A client or file server that reads the frames must point at the family
directory: files now sit under `<root>/l2/`, `<root>/l3/` or
`<root>/mrms/` instead of directly under one shared data folder.

On start a daemon writes
`.owner` (containing `l2`, `l3` or `mrms`) into its directory and exits with
an error if the directory is owned by another daemon, lies inside another
daemon's directory, or contains one (searched two levels deep). Cleanup only
ever walks the daemon's own directory.

`stratocast-l3` also *reads* the MRMS directory (`--mrms-data-dir`, default
`$SC_DATA_ROOT/mrms`) for the full-domain precipitation-type grid used by
single-site precipitation type. Before the merge MRMS and Level III shared
one directory and one `index.db`; consumers that read MRMS frames must now
look in the MRMS directory.

## stratocast-l2

```
--no-http             Disable the admin API
--port N              Admin API port (default 13480)
--admin-bind ADDR     Admin API bind address (default 127.0.0.1)
--catchup             Fetch historical frames on startup
--no-individual-tilts Do not write per-tilt files
--no-volumetric       Do not write volumetric files
--threads N           Worker threads
--data-dir PATH       Data directory (default $SC_DATA_ROOT/l2)
--buffer-count N      Pre-allocated buffers
--buffer-size N       Buffer size in MB
```

## stratocast-l3

```
--no-http             Disable the admin API
--port N              Admin API port (default 13481)
--admin-bind ADDR     Admin API bind address (default 127.0.0.1)
--threads N           Worker threads
--data-dir PATH       Data directory (default $SC_DATA_ROOT/l3)
--mrms-data-dir PATH  MRMS directory to read (default $SC_DATA_ROOT/mrms)
--bits 8|16           Storage bit depth (default 8)
--verbose             Detailed logging
```

`level3_config.json` is read from and written to the working directory
(see `deploy/level3_config.example.json`).

## stratocast-mrms

```
--data-dir PATH       Data directory (default $SC_DATA_ROOT/mrms)
--once                One fetch/process cycle, then exit
--interval N          Seconds between cycles (default 120)
--validate            Read back each RDA file and report coverage
--max-frames N        Frames kept per product (default 180)
--grid-step-deg DEG   Cartesian grid spacing (default 0.02)
--polar               Polar output instead of Cartesian
--no-hrrr / --hrrr-only
```

Run `stratocast-mrms --help` for the polar geometry options.

## Tools

```bash
l2-convert <level2_file>                       # writes ./data/TEST/reflectivity/...
l3-convert <input_dir_or_file> <output_dir> [--bits 8|16]
```

## AWS credentials

The Level II and Level III buckets are public and read anonymously. SQS mode
(`stratocast-l3`) uses the standard AWS credential chain
(`AWS_ACCESS_KEY_ID`, `AWS_SECRET_ACCESS_KEY`, instance profile, ...).
