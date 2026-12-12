/**
 * MrmsProcessor.h - MRMS GRIB2 -> .RDA pseudo-station processor.
 *
 * Fetches NOAA/NCEP MRMS products (with optional HRRR and METAR
 * precipitation-type support), resamples them and writes .RDA frames for the
 * pseudo-station "MRMS" using the Level III RDA writer.
 */

#pragma once

namespace sci::mrms {

/// Parses the command line and runs the processor; returns the process exit
/// status. This is the whole of stratoform-mrms's main().
int run(int argc, char** argv);

} // namespace sci::mrms
