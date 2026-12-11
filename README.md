# StratoCast Ingest

Ingest daemons and tools that turn NEXRAD Level II, NEXRAD Level III and
MRMS data into the `.RDA` frames the StratoCast client reads. Three daemons
share one CMake build, a core library and one AWS library: Level II and
Level III read the public NEXRAD buckets, MRMS reads the public MRMS and HRRR
buckets (with NCEP/NOMADS as fallback), and each writes its own data root.

**Disclaimer**: this is an independent, community-driven implementation. Its
output is **not guaranteed** to match official or production NEXRAD/MRMS
processing. It is **experimental** and must not be used for operational or
safety-critical meteorological purposes.

![How stratocast-ingest works](./docs/images/pipeline_diagram.png)

## Layout

```
stratocast-ingest/
├── CMakeLists.txt        top-level build (SCI_BUILD_L2/L3/MRMS, ENABLE_TESTING)
├── CMakePresets.json     release, dev, asan, aws
├── cmake/                shared compiler / LTO / -march settings
├── core/                 libsci_core   (sci::core)  ThreadPool, BufferPool, gzip,
│                                                    AtomicFile, WebServer, DataRoot, Env
├── aws/                  libsci_aws    (sci::aws)   SDK lifetime, anonymous S3 clients,
│                                                    paged listings, object/byte-range reads
├── level2/               libsci_l2     (sci::l2)    Level II parser, volumes, storage, S3 fetcher
├── level3/               libsci_l3     (sci::l3)    Level III parser, RDA I/O, storage, S3/SQS fetcher
├── mrms/                 libsci_mrms   (sci::mrms)  MRMS GRIB2 -> RDA (needs ecCodes)
├── apps/
│   ├── stratocast-l2/    Level II daemon
│   ├── stratocast-l3/    Level III daemon
│   ├── stratocast-mrms/  MRMS daemon
│   └── tools/
│       ├── l2-convert/   offline Level II -> RDA
│       └── l3-convert/   offline Level III -> RDA
├── third_party/          cpp-httplib (single copy)
├── tests/                core, AWS and Level II tests, tests/data/l2 sample volumes
├── python/               RDA render / dump helpers, system diagram generator
├── deploy/               systemd units and environment template
└── docs/                 build, running, ports/env, formats, per-family docs
```

Each binary links `sci_core`, `sci_aws` and the library of its own family.
All S3 access (client setup, listings, downloads) goes through `sci_aws`;
only the Level III SQS consumer is family-specific. `sci_mrms` uses the
Level III RDA writer internally.

## Status

- **Level III** (`stratocast-l3`) and **MRMS** (`stratocast-mrms`) are stable
  and have run for months of testing.
- **Level II** (`stratocast-l2`) is a **work in progress**: its output format,
  tilt naming and velocity dealiasing may still change.

## Products

- **Level II** moments are stored as 16-bit values at the precision of the
  source data. Velocity is dealiased (region-based); on a tornadic test
  volume it matched the RPG's own dealiased velocity on 99.6-99.9% of gates.
  Tilts are named by the median angle of each cut (split cuts and SAILS
  repeats share one tilt).
- **MRMS reflectivity** is the MRMS *composite* (`MergedReflectivityComposite`,
  the column maximum over all heights), not a single-tilt scan. It is stored
  under the product id `reflectivity` for compatibility with clients.
- **Precipitation type** (MRMS pseudo-station and single-site) is a derived
  product, not an NWS one: a consensus of MRMS PrecipFlag, HRRR categorical
  fields and temperature profile, and recent METAR present weather, masked by
  observed reflectivity. It has been checked in several areas against METAR
  reports and traffic cameras, but **testing is ongoing**: expect errors near
  rain/snow lines, in sleet and freezing rain, and in complex terrain.

## Quick start

```bash
cmake --preset release
cmake --build --preset release
ls build/release/bin    # stratocast-l2 stratocast-l3 stratocast-mrms l2-convert l3-convert
```

Each daemon writes to its own directory, `$SC_DATA_ROOT/<l2|l3|mrms>`
(`SC_DATA_ROOT` defaults to `/srv/stratocast/data`), marks it with a
`.owner` file and refuses to start on a directory owned by another daemon.

## Documentation

- [Building](./docs/BUILD.md)
- [Running the daemons and tools](./docs/RUNNING.md)
- [Ports, environment variables and data roots](./docs/PORTS_AND_ENV.md)
- Level II: [admin API](./docs/l2/HTTP.md), [output format](./docs/l2/FILE_FORMAT.md), [index database](./docs/l2/DATABASE.md)
- Level III / MRMS: [admin API](./docs/l3/HTTP.md), [file format](./docs/l3/FILE_FORMAT.md), [data format](./docs/l3/DATA_FORMAT.md), [storage layout](./docs/l3/STORAGE_LAYOUT.md), [index queries](./docs/l3/INDEX_QUERY.md)
- [Deployment](./deploy/README.md)

## Hardware

Known-working baseline: a 4-core x86_64 CPU (Intel i7-4600M class), 16 GB
RAM, 128 GB SSD, Ubuntu or Linux Mint. Monitoring all stations or writing
3D volumes benefits from 8+ cores, 32 GB RAM and NVMe storage.

## Contributing

See [CONTRIBUTING.md](./CONTRIBUTING.md). Commits follow Conventional
Commits (`feat(l2): ...`, `fix(core): ...`, `docs: ...`).
