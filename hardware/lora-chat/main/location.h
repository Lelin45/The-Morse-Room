#pragma once
/* Coordinates inside a text message, e.g. "LOC 27.7172 85.3240" or "27.7172, 85.3240". */
#include <stdbool.h>

#define LOC_LEN 12      /* "-123.45678" + NUL and one spare */

/* Finds "latitude, longitude": two decimal numbers with at least 3 decimals each and separated
 * by a comma and/or spaces. Returned as text with at most 5 decimals (1 m). */
bool location_find(const char *text, char lat[LOC_LEN], char lon[LOC_LEN]);
