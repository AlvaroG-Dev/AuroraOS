#pragma once
#include <stdio.h>
#define LOG_INFO(...) (printf("I: " __VA_ARGS__), printf("\n"))
#define LOG_WARN(...) (printf("W: " __VA_ARGS__), printf("\n"))
#define LOG_ERR(...) (printf("E: " __VA_ARGS__), printf("\n"))
#define LOG_DEBUG(...) ((void)0)
