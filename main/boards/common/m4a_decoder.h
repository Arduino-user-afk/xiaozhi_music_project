#ifndef M4A_DECODER_H
#define M4A_DECODER_H

#ifdef __cplusplus
extern "C" {
#endif

typedef void* HM4ADecoder;

typedef struct {
    int samprate;       // 采样率
    int nChans;         // 声道数
    int outputSamps;    // 输出样本数
    int bitsPerSample;  // 位深度
} M4AFrameInfo;

// M4A解码器API
HM4ADecoder M4AAllocateDecoder(void);
void M4AFreeDecoder(HM4ADecoder hM4A);
int M4AFindSyncWord(unsigned char *buf, int nBytes);
int M4ADecode(HM4ADecoder hM4A, unsigned char **inbuf, int *bytesLeft, short *outbuf, int useSize);
void M4AGetLastFrameInfo(HM4ADecoder hM4A, M4AFrameInfo *info);

// M4A容器解析
int M4ASkipContainer(unsigned char **buf, int *bytesLeft);

#ifdef __cplusplus
}
#endif

#endif // M4A_DECODER_H
