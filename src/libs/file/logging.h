#pragma once

#include <string>

void keep_early_log();
void setup_logging(const std::string& log_level_str = "info");
void stop_logging_thread();
