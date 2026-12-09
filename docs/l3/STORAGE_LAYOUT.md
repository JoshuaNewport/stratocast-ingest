# Data Storage Layout Documentation

## Directory Structure

All Level III radar products are organized using the following hierarchical structure:

```
BASE_PATH/
└── STATION/
    └── STORAGE_CATEGORY/
        └── TIMESTAMP/
            ├── ELEVATION.RDA
            ├── ELEVATION.RDA
            └── ...
```

### Example

```
/srv/stratocast/data/l3/
├── KTLX/
│   ├── reflectivity/
│   │   └── 20260417_200334/
│   │       ├── 0.5.RDA
│   │       ├── 1.3.RDA
│   │       └── 2.4.RDA
│   ├── velocity/
│   │   └── 20260417_200334/
│   │       ├── 0.5.RDA
│   │       └── 1.3.RDA
│   ├── super_res_reflectivity/
│   │   └── 20260417_200334/
│   │       ├── 0.5.RDA
│   │       ├── 1.3.RDA
│   │       └── 2.4.RDA
│   └── enhanced_echo_tops/
│       └── 20260417_200334/
│           └── 0.0.RDA
├── KEWX/
│   ├── reflectivity/
│   │   └── ...
│   └── ...
└── ...
```

## Storage Categories

Storage categories group related products together in the same directory, allowing multiple products and elevations to coexist. This simplifies adding new products of the same category.

### Defined Storage Categories

| Storage Category | Product Code(s) | Products | Description |
|---|---|---|---|
| `spectrum_width` | 30 | SW | Spectrum width |
| `velocity` | 56 | SRM | Storm-relative mean radial velocity |
| `vil` | 57 | NVL | Vertically integrated liquid |
| `one_hour_rain_acc` | 78 | N1P | 1-hour rainfall accumulation |
| `three_hour_rain_acc` | 79 | N3P | 3-hour rainfall accumulation |
| `storm_total_acc` | 80 | NTP | Storm total rainfall accumulation |
| `digital_precip_array` | 81 | DPA | Digital precipitation array |
| `supplemental_precip_data` | 82 | SPD | Supplemental precipitation data |
| `digital_reflectivity` | 94 | DR | Digital (base) reflectivity |
| `digital_velocity` | 99 | DV | Digital (base) velocity |
| `reflectivity` | 110 | N1Q | Base reflectivity layer 2 |
| `digital_vil` | 134 | DVL | Digital vertically integrated liquid |
| `enhanced_echo_tops` | 135 | EET | Enhanced echo tops |
| `precipitation` | 138 | DSP | Digital storm total precipitation |
| `super_res_reflectivity` | 153 | SDR | Super-resolution reflectivity |
| `super_res_velocity` | 154 | SDV | Super-resolution velocity |
| `super_res_spectrum_width` | 155 | SDW | Super-resolution spectrum width |
| `differential_reflectivity` | 159 | DZD | Digital differential reflectivity |
| `correlation_coefficient` | 161 | DCC | Digital correlation coefficient |
| `specific_differential_phase` | 163 | DKD | Digital specific differential phase |
| `hydrometeor_classification` | 165, 177 | DHC, HHC | Hydrometeor classification |
| `melting_layer` | 166 | ML | Melting layer |
| `one_hour_acc` | 169 | OHA | One hour accumulation |
| `digital_acc_array` | 170 | DAA | Digital accumulation array |
| `digital_storm_total_acc` | 172 | DTA | Digital storm total accumulation |
| `digital_reflectivity_long` | 180 | TDR | Digital reflectivity (long range) |
| `digital_velocity_long` | 182 | TDV | Digital velocity (long range) |

## File Naming Convention

Radar data files use the following naming convention:

```
ELEVATION.RDA
```

Where:
- **ELEVATION**: Radar beam elevation angle in degrees (e.g., 0.5, 1.3, 2.4)
- **RDA**: File extension (Radar Data Archive)

The product type is determined by the `STORAGE_CATEGORY` directory, so the filename only needs the elevation angle.

### Examples

- `0.5.RDA` - Base reflectivity at 0.5° elevation (stored in `reflectivity/`)
- `0.0.RDA` - Enhanced echo tops at 0° elevation (stored in `enhanced_echo_tops/`)
- `1.3.RDA` - Super-resolution reflectivity at 1.3° elevation (stored in `super_res_reflectivity/`)
- `2.4.RDA` - Correlation coefficient at 2.4° elevation (stored in `correlation_coefficient/`)

## Adding New Products

To add a new product to the system:

1. **Add product code to ProductDatabase.cpp** in `InitializeProducts()`:
   ```cpp
   add_product(
       CODE,                           // Unique product code (e.g., 161)
       "SHORTNAME",                    // Product short name (e.g., "DCC")
       "Full Product Description",     // Human-readable description
       {"AWIPS1", "AWIPS2", ...},     // Alternative AWIPS names
       "category",                     // Display category (rarely used)
       "storage_category",             // Storage directory category (key!)
       is_compressed,                  // Compression flag (true/false)
       {PACKET_TYPE1, PACKET_TYPE2}   // Supported packet types
   );
   ```

2. **Choose or create a storage_category**:
   - Use existing category if product belongs to existing group
   - Create new category for new product types following the naming convention: `lowercase_with_underscores`

3. **Example: Adding N0B product to super_res_reflectivity**:
   ```cpp
   add_product(153, "SDR", "Super-Resolution Reflectivity",
               {"N0B", "N1B", "N2B", "N3B"},
               "super_res",                    // category (display)
               "super_res_reflectivity",       // storage_category (filesystem)
               true, {16, 0xAF1F});
   ```

When N0B products are processed, they automatically go to:
```
STATION/super_res_reflectivity/TIMESTAMP/ELEVATION.RDA
```

## Implementation Details

### ProductDatabase

The `ProductDatabase` class manages product metadata:

- **`GetProductStorageCategory(code)`** - Returns the storage category directory name for organizing files
- **`GetProductCategory(code)`** - Returns the display category (rarely used in storage)
- **`GetProductName(code)`** - Returns the product short name for filenames

### FrameStorageManager

Handles file storage with the new directory layout:

- Automatically creates `STATION/STORAGE_CATEGORY/TIMESTAMP/` directories as needed
- File paths: `BASE_PATH/STATION/STORAGE_CATEGORY/TIMESTAMP/ELEVATION.RDA`
- Product type is implicit from the storage category directory
- Supports both individual elevations and volumetric data

### l3-convert

Command-line utility for offline processing:

```bash
l3-convert <input_file_or_dir> <output_dir>
```

Output structure automatically matches the defined storage layout.

## Benefits of This Design

1. **Extensibility**: Adding new products is trivial - just add one line to ProductDatabase
2. **Grouping**: Related products (e.g., all super-res reflectivity) live in the same directory
3. **Clarity**: Directory names clearly indicate data type and storage location
4. **Flexibility**: Multiple elevation angles for the same product coexist naturally
5. **Performance**: Simpler directory traversal compared to nested product folders
6. **Maintainability**: Storage category definition is a single field in the product database
