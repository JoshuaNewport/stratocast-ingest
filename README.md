# StratoCast Ingest

Ingest daemons and tools that turn NEXRAD Level II, NEXRAD Level III and
MRMS data into the `.RDA` frames the StratoCast client reads. This repository
merges the former `nexrad-levelii-pipeline` and `leveliii_processor`
projects into one CMake build with a shared core library.

**Disclaimer**: this is an independent, community-driven implementation. Its
output is **not guaranteed** to match official or production NEXRAD/MRMS
processing. It is **experimental** and must not be used for operational or
safety-critical meteorological purposes.

![Pipeline Diagram](./docs/images/pipeline_diagram.png)

## Layout

```
stratocast-ingest/
├── CMakeLists.txt        top-level build (SCI_BUILD_L2/L3/MRMS, ENABLE_TESTING)
├── CMakePresets.json     release, dev, asan, aws
├── cmake/                shared compiler / LTO / -march settings
├── core/                 libsci_core   (sci::core)  ThreadPool, gzip, AtomicFile,
│                                                    WebServer, DataRoot, Env
├── level2/               libsci_l2     (sci::l2)    Level II parser, volumes, storage, S3 fetcher
├── level3/               libsci_l3     (sci::l3)    Level III parser, RDA I/O, storage, S3/SQS fetcher
├── mrms/                 libsci_mrms   (sci::mrms)  MRMS GRIB2 -> RDA (needs ecCodes)
├── apps/
│   ├── stratocast-l2/    Level II daemon        (was nexrad_pipeline)
│   ├── stratocast-l3/    Level III daemon       (was level3_pipeline)
│   ├── stratocast-mrms/  MRMS daemon            (was mrms_processor)
│   └── tools/
│       ├── l2-convert/   offline Level II -> RDA (was process_to_volumetric)
│       └── l3-convert/   offline Level III -> RDA (was process_level3)
├── third_party/          cpp-httplib (single copy)
├── tests/                core and Level II tests, tests/data/l2 sample volumes
├── python/               RDA render / dump helpers
├── deploy/               systemd units and environment template
└── docs/                 build, running, ports/env, formats, per-family docs
```

Each binary links only `sci_core` and the library of its own family.
`sci_mrms` uses the Level III RDA writer internally.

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
