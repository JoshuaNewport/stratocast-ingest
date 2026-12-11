"""Regenerate docs/images/pipeline_diagram.png: how stratocast-ingest works,
from the NOAA buckets through the daemons to the clients.

Run from the repository root:  python3 python/pipeline_tree_gen.py
"""
import matplotlib.pyplot as plt
import matplotlib.patches as patches
from matplotlib.patches import FancyArrowPatch
import numpy as np

W = 22
PAD = 0.3   # FancyBboxPatch round pad: boxes extend this far past (x, y, w, h)
GAP = 0.75  # clear space between stacked boxes, room for an arrow

# --- GOLD & CHARCOAL THEME ---
color_bg = "#0D0D0D"             # Almost black
color_header_footer = "#1A1A1A"  # Deep charcoal
color_node_bg = "#222222"        # Dark grey nodes
color_band = "#151515"           # Stage bands
color_text_secondary = "#888888" # Darker silver
color_text_dim = "#5A5A5A"
color_gold = "#D4AF37"           # Classic gold
color_gold_arrow = "#B8860B"     # Darker gold for arrows


def stack_rows(heights, bottom=0.8 + 0.5):
    """Bottom y of each row (listed top to bottom) and the total height."""
    ys, y = [], bottom
    for h in reversed(heights):
        ys.append(y + PAD)
        y += h + 2 * PAD + GAP
    return list(reversed(ys)), y - GAP + 0.45 + 1.7


def generate_pipeline_diagram(output_path="docs/images/pipeline_diagram.png"):
    # Rows, top to bottom: sources, sci_aws, daemons, data roots, data server,
    # clients, then the reference strips (sci_core, RDA frame) outside the flow.
    heights = [2.3, 1.6, 2.75, 1.85, 1.25, 1.25, 0.7, 1.25]
    (y_src, y_aws, y_dmn, y_root, y_srv, y_app, y_core, y_rda), H = stack_rows(heights)
    h_src, h_aws, h_dmn, h_root, h_srv, h_app, h_core, h_rda = heights

    def top(y, h):
        return y + h + PAD

    def bot(y):
        return y - PAD

    fig, ax = plt.subplots(figsize=(W, H))
    ax.set_xlim(0, W)
    ax.set_ylim(0, H)
    ax.axis('off')
    fig.patch.set_facecolor(color_bg)
    ax.set_facecolor(color_bg)

    # --- SUBTLE SHIMMER ---
    np.random.seed(42)
    n = 5000
    ax.scatter(np.random.uniform(0, W, n), np.random.uniform(0, H, n), s=1,
               c=color_gold, alpha=np.random.uniform(0.01, 0.05, n),
               edgecolors='none', zorder=0)

    # --- HEADER & FOOTER ---
    ax.add_patch(patches.Rectangle((0, H - 1.7), W, 1.7, facecolor=color_header_footer,
                                   edgecolor='none', zorder=1))
    ax.text(W / 2, H - 0.75, "STRATOCAST INGEST",
            ha='center', va='center', fontweight='black', fontsize=34, color=color_gold, zorder=2)
    ax.text(W / 2, H - 1.35, "HOW NOAA OPEN DATA BECOMES RADAR FRAMES",
            ha='center', va='center', fontweight='bold', fontsize=13, color=color_text_secondary, zorder=2)

    ax.add_patch(patches.Rectangle((0, 0), W, 0.8, facecolor=color_header_footer,
                                   edgecolor='none', zorder=1))
    ax.text(W / 2, 0.4, "• LEVEL II  ·  LEVEL III  ·  MRMS  —  ONE BUILD, SHARED CORE + AWS LIBRARIES •",
            ha='center', va='center', fontweight='bold', fontsize=10, color=color_text_secondary, zorder=2)

    # --- STAGE BANDS (numbered, left margin) ---
    def stage(y0, y1, number, title):
        ax.add_patch(patches.Rectangle((0.25, y0), W - 0.5, y1 - y0, facecolor=color_band,
                                       edgecolor='none', alpha=0.55, zorder=1))
        ax.text(0.85, (y0 + y1) / 2, f"{number}  {title}", rotation=90, ha='center', va='center',
                fontweight='bold', fontsize=11, color=color_text_dim, zorder=2)

    half = GAP / 2 - 0.05
    stage(bot(y_src) - half, top(y_src, h_src) + half, "01", "SOURCES")
    stage(bot(y_aws) - half, top(y_aws, h_aws) + half, "02", "SHARED AWS")
    stage(bot(y_dmn) - half, top(y_dmn, h_dmn) + half, "03", "DAEMONS")
    stage(bot(y_root) - half, top(y_root, h_root) + half, "04", "DATA ROOTS")
    stage(bot(y_app) - half, top(y_srv, h_srv) + half, "05", "DELIVERY")
    stage(bot(y_rda) - half, top(y_core, h_core) + half, "06", "REFERENCE")

    # Node: gold title near the top, italic description lines below it.
    def draw_node(x, y, width, height, label, description="", label_fs=17, desc_fs=11.5):
        ax.add_patch(patches.FancyBboxPatch((x, y), width, height, boxstyle="round,pad=0.3",
                                            facecolor=color_node_bg, edgecolor=color_gold,
                                            linewidth=1.5, zorder=3))
        if not description:
            ax.text(x + width / 2, y + height / 2, label, ha='center', va='center',
                    fontweight='bold', fontsize=label_fs, color=color_gold, zorder=4)
            return
        ax.text(x + width / 2, y + height - 0.15, label, ha='center', va='top',
                fontweight='bold', fontsize=label_fs, color=color_gold, zorder=4)
        if description:
            ax.text(x + width / 2, y + height - 0.8, description, ha='center', va='top',
                    fontsize=desc_fs, style='italic', color=color_text_secondary,
                    linespacing=1.45, zorder=4)

    def draw_pro_arrow(start, end, rad=0.0, dashed=False, label=None, label_xy=None):
        ax.add_patch(FancyArrowPatch(start, end, connectionstyle=f"arc3,rad={rad}",
                                     arrowstyle='->', mutation_scale=20, color=color_gold_arrow,
                                     linewidth=2, linestyle=(0, (5, 4)) if dashed else '-',
                                     shrinkA=6, shrinkB=6, zorder=2))
        if label:
            lx, ly = label_xy if label_xy else ((start[0] + end[0]) / 2, (start[1] + end[1]) / 2)
            ax.text(lx, ly, label, ha='center', va='center', fontsize=10, style='italic',
                    color=color_gold, zorder=5,
                    bbox=dict(boxstyle="round,pad=0.25", facecolor=color_bg, edgecolor='none'))

    x0, x1 = 2.4, 20.85               # outer extent of every row (before PAD)
    full = x1 - x0

    # ---------------------------------------------------------------- 01 ---
    sw = 3.9
    sx = [x0 + i * (full - sw) / 3 for i in range(4)]
    draw_node(sx[0], y_src, sw, h_src, "NEXRAD LEVEL II",
              "s3://unidata-nexrad-level2\nfull radar volumes,\nevery moment and tilt\n~4–6 min per radar")
    draw_node(sx[1], y_src, sw, h_src, "NEXRAD LEVEL III",
              "s3://unidata-nexrad-level3\nderived products per radar\nfound by S3 listing\nor SQS push events")
    draw_node(sx[2], y_src, sw, h_src, "MRMS",
              "s3://noaa-mrms-pds\nCONUS composite reflectivity\n+ PrecipFlag, ~2 min\nNCEP HTTPS fallback")
    draw_node(sx[3], y_src, sw, h_src, "HRRR + METAR",
              "s3://noaa-hrrr-bdp-pds profiles\n(.idx byte ranges)\nNOMADS surface subset\naviationweather METARs")

    # ---------------------------------------------------------------- 02 ---
    draw_node(x0, y_aws, full, h_aws, "SCI_AWS  ·  ONE AWS LAYER FOR ALL THREE DAEMONS",
              "SdkGuard (one ref-counted SDK lifetime)  ·  anonymous S3 clients  ·  bucket names\n"
              "paged ListObjectsV2  ·  GetObject and byte-range reads  ·  SQS client config",
              label_fs=16)
    for x in sx:
        draw_pro_arrow((x + sw / 2, bot(y_src)), (x + sw / 2, top(y_aws, h_aws)))

    # ---------------------------------------------------------------- 03 ---
    dw = 5.45
    dx = [x0 + i * (full - dw) / 2 for i in range(3)]
    draw_node(dx[0], y_dmn, dw, h_dmn, "STRATOCAST-L2",
              "scan each station's day prefix\n"
              "bzip2 records → RadarParser (Msg 31)\n"
              "REF · VEL · SW · ZDR · CC · PHI, 16-bit\n"
              "VEL dealiased · tilts + 3-D volume\n"
              "admin API :13480")
    draw_node(dx[1], y_dmn, dw, h_dmn, "STRATOCAST-L3",
              "adaptive per-product polling / SQS\n"
              "Level III parser: radial, raster,\n"
              "digital 8/16-bit, storm features\n"
              "precip type sampled per radar\n"
              "admin API :13481")
    draw_node(dx[2], y_dmn, dw, h_dmn, "STRATOCAST-MRMS",
              "composite reflectivity, GRIB2\n"
              "CONUS grid, 0.02° every 120 s\n"
              "precip-type consensus:\n"
              "MRMS + HRRR + METAR votes\n"
              "HRRR 850–700 mb steering winds")

    for x in dx:
        draw_pro_arrow((x + dw / 2, bot(y_aws)), (x + dw / 2, top(y_dmn, h_dmn)))
    # HTTPS (curl) path for what has no S3 copy: NOMADS surface subset and METARs
    draw_pro_arrow((x1 + PAD, y_src + 0.5), (x1 + PAD, y_dmn + h_dmn - 0.5),
                   rad=-0.25, dashed=True, label="HTTPS\n(curl)",
                   label_xy=(21.6, (y_src + y_dmn + h_dmn) / 2))

    # ---------------------------------------------------------------- 04 ---
    draw_node(dx[0], y_root, dw, h_root, "$SC_DATA_ROOT/l2",
              "STATION/product/time/<tilt>.RDA\n+ volumetric.RDA\nindex.db (levelii_frames)", label_fs=16)
    draw_node(dx[1], y_root, dw, h_root, "$SC_DATA_ROOT/l3",
              "STATION/product/time/<tilt>.RDA\nindex.db (frames)\nretention per station + product", label_fs=16)
    draw_node(dx[2], y_root, dw, h_root, "$SC_DATA_ROOT/mrms",
              "MRMS/mrms/product/time/0.0.RDA\nindex.db (frames)\nfull type grid + steering winds", label_fs=16)

    for x in dx:
        draw_pro_arrow((x + dw / 2, bot(y_dmn)), (x + dw / 2, top(y_root, h_root)))
    # MRMS output feeds Level III single-site precip type (read back from disk)
    draw_pro_arrow((dx[2] + 0.5, top(y_root, h_root)), (dx[1] + dw - 0.5, bot(y_dmn)),
                   dashed=True, label="MRMS type grid + winds → per-radar precip type",
                   label_xy=((dx[1] + dw + dx[2]) / 2, (top(y_root, h_root) + bot(y_dmn)) / 2))

    # ---------------------------------------------------------------- 05 ---
    draw_node(x0, y_srv, full, h_srv, "DATA SERVER  (serve.py)",
              "merges the three index.db files  ·  serves frame lists and /radar/STATION/... files over HTTP",
              label_fs=16)
    draw_node(x0, y_app, full, h_app, "CLIENTS",
              "poll frame lists, download .RDA files, decode levels back to physical values and render",
              label_fs=16)
    draw_node(x0, y_core, full, h_core,
              "SCI_CORE  (linked by every daemon)   ThreadPool · BufferPool · gzip · AtomicFile · WebServer · DataRoot · Env",
              label_fs=12.5)
    draw_node(x0, y_rda, full, h_rda, "THE RDA FRAME ON THE WIRE",
              "gzip( 4-byte size · JSON metadata · gate bitmask · packed 8/16-bit levels )"
              "      value = qmin + level / (2^bits − 1) · (qmax − qmin)",
              label_fs=14, desc_fs=11.5)

    for x in dx:
        draw_pro_arrow((x + dw / 2, bot(y_root)), (x + dw / 2, top(y_srv, h_srv)))
    draw_pro_arrow((W / 2, bot(y_srv)), (W / 2, top(y_app, h_app)))
    ax.text(W / 2 + 0.25, (bot(y_srv) + top(y_app, h_app)) / 2, "HTTP", ha='left', va='center',
            fontsize=10, style='italic', color=color_gold, zorder=5)

    plt.savefig(output_path, dpi=150, bbox_inches='tight', pad_inches=0,
                facecolor=fig.get_facecolor())
    print(f"System diagram generated: {output_path}")


if __name__ == "__main__":
    generate_pipeline_diagram()
