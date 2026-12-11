#pragma once

// The download buffer pool is shared with Level II; it lives in sci::core.
#include "sci/core/BufferPool.h"

namespace sci::l3 {

using sci::core::BufferPool;
using sci::core::ScopedBuffer;

} // namespace sci::l3
