# .RDA (Radar Data Archive) File Format Specification

The `.RDA` format is a compressed, bitmask-optimized format for storing NEXRAD Level II radar data. The current format is in testing and thus may change

## File Structure

The entire file is compressed using **Gzip**.

Once decompressed, the file follows this structure:

| Offset | Size (bytes) | Description |
|--------|--------------|-------------|
| 0      | 4            | **Metadata Size (S)**: Little-endian 32-bit unsigned integer. |
| 4      | S            | **Metadata**: UTF-8 encoded JSON string. |
| 4 + S  | B            | **Bitmask**: Packed bitmask where each bit represents a data point. |
| 4 + S + B | V         | **Quantized Values**: One 8-bit or 16-bit (little-endian) value per "set" bit. |

### 1. Metadata (JSON)

The metadata block contains essential information about the radar frame or sweep.

**Key Map:**
- `s`: Station ID (e.g., "KTLX")
- `p`: Product type (e.g., "reflectivity", "velocity", "spectrum_width", "differential_reflectivity", "differential_phase", "correlation_coefficient")
- `t`: Timestamp (format: `YYYYMMDD_HHMMSS`)
- `e`: Elevation angle (tilt) in degrees.
- `f`: Format type (`"b"` for bitmask).
- `r`: Ray count (number of radials in the sweep).
- `g`: Gate count (number of range bins per ray).
- `gs`: Gate spacing (meters).
- `fg`: First gate distance (meters).
- `v`: Total number of valid (non-zero) data points.
- `b`: (Optional) Bits per value: `16` for little-endian uint16 values. Absent means 8-bit.
- `qmin`, `qmax`: (Optional) Physical value range used for quantization. Absent means the product defaults below.
- `tilts`: (Optional) Array of tilt angles if the file contains a full volume.
- `dualpol`: (Optional) Object containing dual-polarimetric metadata:
    - `sys_diff_refl`: System Differential Reflectivity (dB).
    - `sys_diff_phase`: System Differential Phase (deg).

### 2. Bitmask

The bitmask is a packed array of bits.
- **Total bits**: `ray_count * gate_count`
- **Total bytes (B)**: `ceil((ray_count * gate_count) / 8)`
- **Mapping**: Bit at index `i = (ray_idx * gate_count) + gate_idx` corresponds to the data point at `[ray_idx, gate_idx]`.
- **Bit Order**: Within a byte, bits are stored from Most Significant Bit (MSB) to Least Significant Bit (LSB). The bit at index 0 is `(byte[0] >> 7) & 1`.

### 3. Quantized Values

Only the data points marked as `1` in the bitmask are stored in this array.
- **Count**: Equal to the number of `1` bits in the bitmask (`v`).
- **Data type**: `uint8`, or little-endian `uint16` when `b` is 16. Level 0 means no data.
- **De-quantization**: `qmin + level / L * (qmax - qmin)`, with `L = 255` (8-bit) or `L = 65535` (16-bit).
  Default ranges when `qmin`/`qmax` are absent:
  - **Reflectivity**: `-32.0 .. 94.5` dBZ
  - **Velocity**: `-100.0 .. 100.0` m/s
  - **Spectrum Width**: `0.0 .. 64.0` m/s
  - **Differential Reflectivity**: `-16.0 .. 20.0` dB
  - **Differential Phase**: `0.0 .. 360.0` deg
  - **Correlation Coefficient**: `0.0 .. 1.1`

Level II frames are written 16-bit with `qmin`/`qmax`, so values keep the
precision of the source data (the step is under 0.003 dB/m/s for every moment
and 0.00002 for correlation coefficient).

### 4. Tilts and velocity

- Each tilt file holds one sweep: of the sweeps at that angle, the one with the
  most data (ties go to the earliest). Sweep angles are the median of their
  radials, and sweeps within 0.05 deg are one tilt, so split cuts and SAILS
  repeats share a file name (e.g. `0.5.RDA`).
- Velocity is dealiased before it is written (region-based, see
  `level2/include/sci/l2/Dealias.h`), so values can exceed the Nyquist
  velocity. Checked against the RPG's dealiased Level III velocity on a
  tornadic volume: 99.6-99.9% of gates within 2 m/s.

## Accessing Data

To access data at a specific ray and gate index:
1. Decompress the file.
2. Read the 4-byte metadata size.
3. Parse the JSON metadata.
4. Calculate the bit index: `bit_idx = (ray_idx * gate_count) + gate_idx`.
5. Check if bit `bit_idx` is set in the bitmask.
6. If set, count the number of set bits from `0` to `bit_idx - 1`. Let this count be `k`.
7. The value is at `quantized_values[k]` (element `k`, 1 or 2 bytes each).

## Rendering

A Python helper script `render_radar.py` is provided to decode and visualize `.RDA` files.

```bash
python render_radar.py path/to/file.RDA
```
