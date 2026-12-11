#pragma once

#if defined(__ANDROID__)

#include <cpr/cpr.h>

cpr::SslOptions android_ca();
std::string android_ca_path();

#endif
