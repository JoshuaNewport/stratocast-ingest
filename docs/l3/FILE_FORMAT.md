# .RDA (Radar Data Archive) File Format Specification

The `.RDA` format is a compressed, bitmask-optimized format for storing NEXRAD Level III radar data. The current format is in testing and thus may change

## File Structure

The entire file is compressed using **Gzip**.

Once decompressed, the file follows this structure:

| Offset | Size (bytes) | Description |
|--------|--------------|-------------|
| 0      | 4            | **Metadata Size (S)**: Little-endian 32-bit unsigned integer. |
| 4      | S            | **Metadata**: UTF-8 encoded JSON string. |
| 4 + S  | B            | **Bitmask**: Packed bitmask where each bit represents a data point. |
| 4 + S + B | V         | **Quantized Values**: Array of `b/8`-byte quantized values (8 or 16 bits) for "set" bits. |

### 1. Metadata (JSON)

The metadata block contains essential information about the radar frame or sweep.

**Key Map:**
- `s`: Station ID (e.g., "KTLX")
- `pc`: (Optional) Product code (written by the daemon).
- `p`: Product type or name (e.g., "digital_reflectivity", "super_res_velocity", "N0B", "spectrum_width", "differential_reflectivity", "correlation_coefficient").
- `t`: Timestamp (format: `YYYYMMDD_HHMMSS`).
- `e`: Elevation angle (tilt) in degrees (single-frame files).
- `f`: Format type (`"b"` for bitmask).
- `b`: Storage bit depth (`8` or `16`).
- `r`: Ray count (number of radials in the sweep).
- `g`: Gate count (number of range bins per ray).
- `gs`: Gate spacing (kilometers).
- `fg`: First gate distance (kilometers).
- `v`: Total number of valid (non-zero) data points.
- `qmin`: Minimum physical value mapped to quantized level 0.
- `qmax`: Maximum physical value mapped to quantized level 255 (or 65535 for 16-bit).
- `tilts`: (Optional) Array of tilt angles if the file contains a full volume.

### 2. Bitmask

The bitmask is a packed array of bits.
- **Total bits**: `ray_count * gate_count`
- **Total bytes (B)**: `ceil((ray_count * gate_count) / 8)`
- **Mapping**: Bit at index `i = (ray_idx * gate_count) + gate_idx` corresponds to the data point at `[ray_idx, gate_idx]`.
- **Bit Order**: Within a byte, bits are stored from Most Significant Bit (MSB) to Least Significant Bit (LSB). The bit at index 0 is `(byte[0] >> 7) & 1`.
- **Valid bits**: A bit is set only for valid data points (NEXRAD levels 2-255). Levels 0 (below SNR threshold) and 1 (range folded) are flags, not physical data, and are never stored.

### 3. Quantized Values

Only the data points marked as `1` in the bitmask are stored in this array.
- **Total bytes (V)**: Equal to the number of `1` bits in the bitmask, multiplied by the value width (`b/8` bytes).
- **Data type**: `uint8` (0-255) for 8-bit storage, `uint16` (0-65535) for 16-bit storage.
- **De-quantization**:
  The raw value is mapped to a physical value using the `qmin`/`qmax` from the metadata when present:
  ```
  value = qmin + (raw / QUANT_MAX) * (qmax - qmin)
  ```
  where `QUANT_MAX` is `255.0` for 8-bit storage and `65535.0` for 16-bit storage.
  If `qmin`/`qmax` are absent, the per-product defaults below apply:
  - **Reflectivity**: `min = -33.0, max = 94.5`
  - **Velocity**: `min = -64.5, max = 63.0`
  - **Spectrum Width**: `min = 0.0, max = 64.0`
  - **Differential Reflectivity**: `min = -8.0, max = 8.0`
  - **Differential Phase**: `min = 0.0, max = 360.0`
  - **Correlation Coefficient**: `min = 0.0, max = 1.1`
  - **Dequantized Value**: `min + (uint8_val / 255.0) * (max - min)`

## Accessing Data

To access data at a specific ray and gate index:
1. Decompress the file.
2. Read the 4-byte metadata size.
3. Parse the JSON metadata.
4. Calculate the bit index: `bit_idx = (ray_idx * gate_count) + gate_idx`.
5. Check if bit `bit_idx` is set in the bitmask.
6. If set, count the number of set bits from `0` to `bit_idx - 1`. Let this count be `k`.
7. The value is at `quantized_values[k]`.

## Rendering

A Python helper script `render_radar.py` is provided to decode and visualize `.RDA` files.

```bash
python render_radar.py path/to/file.RDA
```
