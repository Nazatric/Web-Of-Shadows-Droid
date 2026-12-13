#pragma once
#include <rex/logging/log_category.h>

#define EOT_TRACE(...) REXGPU_TRACE(__VA_ARGS__)
#define EOT_DEBUG(...) REXGPU_DEBUG(__VA_ARGS__)
#define EOT_INFO(...) REXGPU_INFO(__VA_ARGS__)
#define EOT_WARN(...) REXGPU_WARN(__VA_ARGS__)
#define EOT_ERROR(...) REXGPU_ERROR(__VA_ARGS__)
#define EOT_CRITICAL(...) REXGPU_CRITICAL(__VA_ARGS__)
