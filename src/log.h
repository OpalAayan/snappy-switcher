/* src/log.h - Shared logging macros and verbosity flag */
#ifndef LOG_H
#define LOG_H

#include <stdbool.h>
#include <stdio.h>

/* Defined in src/main.c; enabled via --verbose / -v */
extern bool g_verbose;

/* Operational / warning / error logs (always emitted) */
#define SNAPPY_LOG(tag, fmt, ...) \
  fprintf(stderr, "[" tag "] " fmt "\n", ##__VA_ARGS__)

/* Verbose diagnostic logs (emitted only when --verbose / -v is passed) */
#define SNAPPY_VLOG(tag, fmt, ...) \
  do { \
    if (g_verbose) \
      fprintf(stderr, "[" tag "] " fmt "\n", ##__VA_ARGS__); \
  } while (0)

#endif /* LOG_H */
