/*
 * Built-in internet radio stations (1150), generated from the user's CSV.
 * Fields: region <TAB> type <TAB> name <TAB> url, one station per line.
 */
#pragma once
#include <stdbool.h>

typedef struct {
    const char *region;
    const char *type;
    const char *name;
    const char *url;
} local_station_t;

int  iradio_local_count(void);
bool iradio_local_get(int i, local_station_t *out);
/* Unique values: copies into buf[i] (each at least cap bytes); returns count */
int  iradio_local_regions(char buf[][24], int max);
int  iradio_local_types(char buf[][16], int max);
/* Station indices matching region/type ("" = any), returns count */
int  iradio_local_filter(const char *region, const char *type, int *indices, int max);
