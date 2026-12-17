/*----------------------------------------------*/
/* TJpgDec System Configurations R0.03          */
/* Fixed configuration for the SD Pro clock      */
/* (replaces Espressif's sdkconfig-driven copy). */
/*----------------------------------------------*/

#define JD_SZBUF        512   /* Stream input buffer size */
#define JD_FORMAT       1     /* Output RGB565 */
#define JD_USE_SCALE    0     /* No output descaling */
#define JD_TBLCLIP      0     /* No saturation table (saves 1 KB) */
#define JD_FASTDECODE   1     /* 32-bit barrel shifter, no extra RAM tables */
#define JD_DEFAULT_HUFFMAN 0  /* Images carry their own Huffman tables */
