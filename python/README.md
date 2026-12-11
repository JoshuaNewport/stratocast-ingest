# Python helpers

Debugging and documentation scripts. They read `.RDA` files directly and are
not needed to run the daemons.

| Script | Purpose |
| --- | --- |
| `l2/render_radar.py` | Render a Level II `.RDA` frame (bitmask format) to PNG |
| `l3/render_radar.py` | Render a Level III / MRMS `.RDA` frame to PNG |
| `l3/write_radar.py`  | Dump a Level III / MRMS `.RDA` file to JSON or text |
| `pipeline_tree_gen.py` | Regenerate the system diagram `docs/images/pipeline_diagram.png` (run from the repo root) |

Dependencies: `numpy`, `matplotlib`.
