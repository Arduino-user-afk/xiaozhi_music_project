/**
 * AAC-LC Decoder Header
 * Simplified AAC decoder for ESP32
 */

#ifndef AAC_DECODE_H
#define AAC_DECODE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
typedef void* AACDecHandle;

typedef struct {
    int sample_rate;
    int channels;
    int samples;
    int error;
} AACFrameInfo;

// API
AACDecHandle aac_decoder_open(void);
void aac_decoder_close(AACDecHandle handle);
int aac_decoder_decode(AACDecHandle handle, uint8_t *input, int input_len, 
                       int16_t *output, AACFrameInfo *info);

#ifdef __cplusplus
}
#endif

#endif // AAC_DECODE_H
