// A second copy of the JPEG decoder for device_test.c, with the portable C
// inner loops instead of the assembly and all its functions renamed.
#define JPEG420_FORCE_C 1
#define jpeg420_init portable_init
#define jpeg420_decode portable_decode
#define jpeg420_block portable_block
#define jpeg420_columns portable_columns
#define jpeg420_rows_c portable_rows_c
#define jpeg420_rows_y565 portable_rows_y565
#define jpeg420_rows_y888 portable_rows_y888
#define jpeg420_rows_y444 portable_rows_y444
#define jpeg420_chroma portable_chroma
#define jpeg420_chroma_fill portable_chroma_fill
#include "../src/jpeg420.c"
