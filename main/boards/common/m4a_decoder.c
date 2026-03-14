/**
 * M4A/AAC解码器实现
 * 使用自定义的AAC解码库
 */

#include "m4a_decoder.h"
#include "aac_decode.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <esp_log.h>

static const char *TAG = "M4ADecoder";

// M4A解码器结构
typedef struct {
    AACDecHandle aac_decoder;  // AAC解码器句柄
    M4AFrameInfo lastFrameInfo;
    int frames_decoded;
    int sample_index;
} M4ADecoder;

// 分配M4A解码器
HM4ADecoder M4AAllocateDecoder(void) {
    M4ADecoder *decoder = (M4ADecoder *)calloc(1, sizeof(M4ADecoder));
    if (!decoder) {
        ESP_LOGE(TAG, "Failed to allocate M4A decoder");
        return NULL;
    }
    
    // 创建AAC解码器
    decoder->aac_decoder = aac_decoder_open();
    if (!decoder->aac_decoder) {
        ESP_LOGE(TAG, "Failed to create AAC decoder");
        free(decoder);
        return NULL;
    }
    
    // 初始化帧信息
    decoder->lastFrameInfo.samprate = 44100;
    decoder->lastFrameInfo.nChans = 2;
    decoder->lastFrameInfo.bitsPerSample = 16;
    decoder->lastFrameInfo.outputSamps = 2048;
    
    decoder->frames_decoded = 0;
    decoder->sample_index = 0;
    
    ESP_LOGI(TAG, "M4A/AAC decoder created");
    return (HM4ADecoder)decoder;
}

// 释放M4A解码器
void M4AFreeDecoder(HM4ADecoder hM4A) {
    if (!hM4A) return;
    
    M4ADecoder *decoder = (M4ADecoder *)hM4A;
    
    if (decoder->aac_decoder) {
        aac_decoder_close(decoder->aac_decoder);
    }
    
    free(decoder);
    ESP_LOGI(TAG, "M4A decoder freed");
}

// AAC解码
int M4ADecode(HM4ADecoder hM4A, unsigned char **inbuf, int *bytesLeft, short *outbuf, int useSize) {
    M4ADecoder *decoder = (M4ADecoder *)hM4A;
    
    if (!decoder || !inbuf || !*inbuf || !bytesLeft || !outbuf) {
        return -1;  // ERR_M4A_NULL_POINTER
    }
    
    int bytes = *bytesLeft;
    
    // 需要至少一些数据
    if (bytes < 128) {
        return -1;  // ERR_M4A_INDATA_UNDERFLOW
    }
    
    // 调用AAC解码
    AACFrameInfo frame_info;
    int consumed = aac_decoder_decode(decoder->aac_decoder, *inbuf, bytes,
                                      outbuf, &frame_info);
    
    if (consumed > 0 && frame_info.error == 0) {
        // 解码成功
        // 更新输入指针
        *inbuf += consumed;
        *bytesLeft -= consumed;
        
        // 更新帧信息
        decoder->lastFrameInfo.samprate = frame_info.sample_rate;
        decoder->lastFrameInfo.nChans = frame_info.channels;
        decoder->lastFrameInfo.outputSamps = frame_info.samples;
        
        decoder->sample_index += frame_info.samples / frame_info.channels;
        decoder->frames_decoded++;
        
        if (decoder->frames_decoded % 100 == 0) {
            ESP_LOGI(TAG, "AAC decoded %d frames (%d Hz, %d ch, %d samples)",
                     decoder->frames_decoded, frame_info.sample_rate,
                     frame_info.channels, frame_info.samples);
        }
        
        return 0;  // ERR_M4A_NONE
    } else {
        // 解码失败或需要更多数据
        // 跳过一些数据
        int skip = (consumed > 0) ? consumed : 256;
        if (skip > bytes) skip = bytes;
        
        *inbuf += skip;
        *bytesLeft -= skip;
        
        return -1;  // ERR_M4A_INDATA_UNDERFLOW
    }
}

// 获取最后一帧信息
void M4AGetLastFrameInfo(HM4ADecoder hM4A, M4AFrameInfo *info) {
    M4ADecoder *decoder = (M4ADecoder *)hM4A;
    if (decoder && info) {
        *info = decoder->lastFrameInfo;
    }
}

// 查找ADTS同步字（0xFFF）
int M4AFindSyncWord(unsigned char *buf, int nBytes) {
    for (int i = 0; i < nBytes - 1; i++) {
        if (buf[i] == 0xFF && (buf[i+1] & 0xF0) == 0xF0) {
            return i;
        }
    }
    return -1;
}

// 跳过MP4容器头，找到mdat box
int M4ASkipContainer(unsigned char **buf, int *bytesLeft) {
    unsigned char *ptr = *buf;
    int bytes = *bytesLeft;
    int offset = 0;
    
    // 查找mdat box（存放实际音频数据）
    while (offset < bytes - 8) {
        uint32_t box_size = (ptr[offset] << 24) | (ptr[offset+1] << 16) | 
                           (ptr[offset+2] << 8) | ptr[offset+3];
        char box_type[5] = {ptr[offset+4], ptr[offset+5], ptr[offset+6], ptr[offset+7], 0};
        
        if (strcmp(box_type, "mdat") == 0 || strcmp(box_type, "moof") == 0) {
            // 找到音频数据box，跳过8字节box头
            *buf += offset + 8;
            *bytesLeft -= (offset + 8);
            ESP_LOGI(TAG, "Found %s box at offset %d", box_type, offset);
            return offset + 8;
        }
        
        // 跳到下一个box
        if (box_size < 8 || box_size > (uint32_t)(bytes - offset)) {
            break;
        }
        offset += box_size;
    }
    
    ESP_LOGW(TAG, "Could not find mdat/moof box, treating as raw AAC");
    return 0;
}
