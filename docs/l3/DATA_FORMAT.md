# Level III Data Format Documentation

## Binary Storage Format

All Level III data uses the same bitmask-quantized format:

```
[4-byte little-endian metadata size][JSON metadata][bitmask bytes][quantized value bytes]
```

- **Metadata size**: 4-byte unsigned integer (little-endian)
- **JSON metadata**: UTF-8 encoded JSON with product-specific fields (see [FILE_FORMAT.md](./FILE_FORMAT.md))
- **Bitmask**: 1 bit per grid cell (1 = valid data, 0 = missing)
- **Values**: `uint8_t` (0-255) or `uint16_t` (0-65535) depending on storage bit depth, only stored for cells where bitmask=1

Compression: gzip applied to the entire uncompressed data.

---

## Quantization Parameters

Values are quantized using:

```
normalized = (value - min) / (max - min)
quantized = round(normalized * 255)        # 8-bit storage
quantized = round(normalized * 65535)      # 16-bit storage
```

To decode:

```
value = min + (quantized / QUANT_MAX) * (max - min)
```

where `QUANT_MAX` is `255.0` for 8-bit storage and `65535.0` for 16-bit storage.

When the file metadata contains `qmin`/`qmax`, those values are authoritative and override the defaults below.

### Per-Product Defaults

These defaults are used by the parser when a Product Description Block (PDB) scale/offset is absent or invalid:

| Product Code(s) | Product | Min Value | Max Value | Step | Units | Notes |
|--------------|----------|-----------|-----------|------|-------|-------|
| 94, 153, 180, 186 | Digital Reflectivity (DR/SDR/TDR/TZL) | -33.0 | 94.5 | 0.5 | dBZ | `dBZ = (level - 2) * 0.5 - 32.0` |
| 99, 154, 182 | Digital Velocity (DV/SDV/TDV) | -64.5 | 63.0 | 0.5 | m/s | `v (m/s) = (level - 129) * 0.5` |
| 30, 155 | Spectrum Width (SW/SDW) | 0.0 | 64.0 | — | m/s | |
| 56 | Storm Relative Mean Radial Velocity (SRM) | -33.18 | 32.41 | 0.257 | m/s | 0.5 kt resolution, converted to m/s |
| 57 | Vertically Integrated Liquid (NVL) | 0.0 | 80.0 | — | kg/m² | |
| 134 | Digital VIL (DVL) | -2.0 | 253.0 | — | — | Raw fallback; PDB scale/offset overrides |
| 78, 79, 80 | Rainfall Accumulation (N1P/N3P/NTP) | -0.2 | 1.3 | 0.1 | in | |
| 81 | Digital Precipitation Array (DPA) | -0.1 | 12.65 | 0.05 | in | |
| 169, 138 | One-Hour/Storm Total (OHA/DSP) | -0.02 | 2.53 | 0.01 | in | |
| 170 | Digital Accumulation Array (DAA) | -0.2 | 25.3 | 0.1 | mm | |
| 172 | Digital Storm Total Accumulation (DTA) | -2.0 | 253.0 | 1.0 | mm | |
| 135 | Enhanced Echo Tops (EET) | 0.0 | 230.0 | — | kft | |
| 159 | Digital Differential Reflectivity (DZD) | -8.0 | 8.0 | — | dB | |
| 161 | Digital Correlation Coefficient (DCC) | 0.0 | 1.1 | — | ratio | Unitless |
| 163 | Digital Specific Differential Phase (DKD) | 0.0 | 360.0 | — | deg/km | |
| 110 | Base Reflectivity Layer 2 (N1Q) | -33.0 | 94.5 | 0.5 | dBZ | |
| 82 | Supplemental Precipitation Data (SPD) | 0.0 | 2.55 | — | in | |
| 165, 177 | Hydrometeor Classification (DHC/HHC) | — | — | — | — | Discrete categories, not bitmask-quantized |
| 166 | Melting Layer (ML) | — | — | — | — | Discrete categories, not bitmask-quantized |

### Digital Product PDB Scaling (Py-ART / MetPy Convention)

Digital radial products (codes 94, 99, 153, 154, 155, 182, 186) carry their scale in Product Description Block (PDB) words HW 31-32 (ICD 2620001 §5.1):

```
value(level) = HW31/10 + (level - 2) * HW32/10
```

where `HW31` is the minimum data value × 10 and `HW32` is the data increment × 10. This matches the MetPy `DigitalMapper` and Py-ART decoding convention exactly. In terms of the linear `qmin`/`qmax` model:

```
qmin = HW31/10 - 2 * HW32/10     (value at level 0)
qmax = HW31/10 + 253 * HW32/10   (value at level 255)
```

For example, with `HW31 = -320` and `HW32 = 5` (reflectivity), this yields `qmin = -33.0, qmax = 94.5`. With `HW31 = -635` and `HW32 = 5` (velocity), it yields `qmin = -64.5, qmax = 63.0`.

---

## Level III Product List

This table reflects the products registered in `level3/src/ProductDatabase.cpp`:

| Code | Name | AWIPS | Category | Storage Category |
|------|------|-------|----------|------------------|
| 30 | SW | NSW | Spectrum Width | spectrum_width |
| 56 | SRM | N0S,N1S,N2S,N3S | Storm Relative Mean Radial Velocity | velocity |
| 57 | NVL | NVL | Vertically Integrated Liquid | vil |
| 78 | N1P | N1P | 1-hour Rainfall | one_hour_rain_acc |
| 79 | N3P | N3P | 3-hour Rainfall | three_hour_rain_acc |
| 80 | NTP | NTP | Storm Total Rainfall | storm_total_acc |
| 81 | DPA | DPA | Digital Precipitation Array | digital_precip_array |
| 82 | SPD | SPD | Supplemental Precipitation | supplemental_precip_data |
| 94 | DR | N0Q,N1Q,N2Q,NAQ,NBQ | Digital Reflectivity | digital_reflectivity |
| 99 | DV | N0U,N1U,N2U,N3U | Digital Velocity | digital_velocity |
| 110 | N1Q | N1Q | Base Reflectivity Layer 2 | reflectivity |
| 134 | DVL | DVL | Digital VIL | digital_vil |
| 135 | EET | EET | Enhanced Echo Tops | enhanced_echo_tops |
| 138 | DSP | DSP | Digital Storm Total Precip | precipitation |
| 153 | SDR | NXB,NYB,NZB,N0B,NAB,N1B,NBB,N2B,N3B | Super-Res Reflectivity | super_res_reflectivity |
| 154 | SDV | NXG,NYG,NZG,N0G,NAG,N1G,NBU,N2U,N3U | Super-Res Velocity | super_res_velocity |
| 155 | SDW | NXW,NYW,NZW,N0W,NAW,N1W,NBW,N2W,N3W | Super-Res Spectrum Width | super_res_spectrum_width |
| 159 | DZD | NXX,NYX,NZX,N0X,NAX,N1X,NBX,N2X,N3X | Digital Differential Reflectivity | differential_reflectivity |
| 161 | DCC | NXC,NYC,NZC,N0C,NAC,N1C,NBC,N2C,N3C | Digital Correlation Coefficient | correlation_coefficient |
| 163 | DKD | N0K,N1K,N2K,N3K | Digital Specific Differential Phase | specific_differential_phase |
| 165 | DHC | N0H,N1H | Digital Hydrometeor Classification | hydrometeor_classification |
| 166 | ML | ML | Melting Layer | melting_layer |
| 169 | OHA | OHA | One Hour Accumulation | one_hour_acc |
| 170 | DAA | DAA | Digital Accumulation Array | digital_acc_array |
| 172 | DTA | DTA | Digital Storm Total Accumulation | digital_storm_total_acc |
| 177 | HHC | HHC | Hybrid Hydrometeor Classification | hydrometeor_classification |
| 180 | TDR | TZ0,TZ1,TZ2 | Digital Reflectivity (Long Range) | digital_reflectivity_long |
| 182 | TDV | TV0,TV1,TV2 | Digital Velocity (Long Range) | digital_velocity_long |

Note: hydrometeor classification and melting layer products use discrete categories and are not bitmask-quantized.

## Metadata Fields

### Frame-level (single elevation)

| Field | Type | Description |
|-------|------|-------------|
| s | string | Station identifier (e.g., "KTLX") |
| pc | int | Product code (written by the daemon) |
| p | string | Product name or category |
| t | string | Timestamp (format: YYYYMMDD_HHMMSS) |
| e | float | Elevation angle (degrees) |
| f | string | Format type ("b" = bitmask) |
| b | int | Storage bit depth (8 or 16) |
| r | int | Number of rays (typically 360 or 720) |
| g | int | Number of gates |
| gs | float | Gate spacing (kilometers) |
| fg | float | First gate range (kilometers) |
| v | int | Number of quantized values stored |
| qmin | float | Physical value mapped to quantized level 0 |
| qmax | float | Physical value mapped to quantized level 255 (or 65535) |

### Volumetric (multiple elevations)

| Field | Type | Description |
|-------|------|-------------|
| s | string | Station identifier |
| p | string | Product name |
| t | string | Timestamp |
| f | string | Format type ("b" = bitmask) |
| b | int | Storage bit depth (8 or 16) |
| tilts | array | List of elevation angles |
| r | int | Number of rays |
| g | int | Number of gates |
| gs | float | Gate spacing (kilometers) |
| fg | float | First gate range (kilometers) |
| v | int | Total values across all tilts |
| qmin | float | Physical value mapped to quantized level 0 |
| qmax | float | Physical value mapped to quantized level 255 (or 65535) |

---

## Data Values

- **Value 0**: Below Signal-to-Noise Ratio threshold (no data)
- **Value 1**: Range ambiguous / overlaid data (range folding)
- **Values 2-255**: Valid data, mapped to product-specific range

Levels 0 and 1 are flags, not physical data, and are **not stored** in the `.RDA` format: the bitmask is only set for levels 2-255 (both `RdaWriter` and the daemon filter on `level > 1`). Note that a linear de-quantization of level 1 would produce the most extreme value of the range (e.g. -64.0 m/s for velocity); `render_radar.py` also masks levels 0/1 for backwards compatibility with files written before this filter was added.

---

## File Extensions

- Single frame: `{elevation}.RDA` (e.g., `0.5.RDA`, `1.5.RDA`)
- Volumetric: `volumetric.RDA`
- Index: `index.db` (SQLite database in the storage root)
- Service config: `level3_config.json` (in the storage root)

---