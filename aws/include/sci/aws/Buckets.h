#pragma once

// Public NOAA Open Data buckets read by the ingest daemons (all us-east-1,
// anonymous access).
namespace sci::aws {

inline constexpr const char* kRegion = "us-east-1";
inline constexpr const char* kNexradLevel2Bucket = "unidata-nexrad-level2";
inline constexpr const char* kNexradLevel3Bucket = "unidata-nexrad-level3";
inline constexpr const char* kMrmsBucket = "noaa-mrms-pds";
inline constexpr const char* kHrrrBucket = "noaa-hrrr-bdp-pds";

} // namespace sci::aws
