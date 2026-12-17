#pragma once

// Moodycamel is header-only. Rewrite its namespace while parsing the upstream
// header so the resulting symbols cannot collide with another copy in a
// process.
#define moodycamel exasol::udf::v2::third_party::moodycamel
#include <readerwriterqueue.h>
#undef moodycamel

namespace exasol::udf::v2
{

template <typename T>
using BlockingReaderWriterQueue = third_party::moodycamel::BlockingReaderWriterQueue<T>;

} // namespace exasol::udf::v2
