#include "camera.hpp"
#include "esp_camera.h"
#include "jpeg_decoder.h"
#include "img_converters.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <utility>

static bool ready=false;
static uint8_t *rgb=nullptr;
// Copy of the last analysed frame: evidence attached to caregiver notifications.
constexpr size_t JPEG_MAX=32*1024;
static uint8_t *jpeg_copy=nullptr;
static size_t jpeg_len=0;
static int64_t jpeg_ms=-1;
void camera_stop() {
    if(ready) esp_camera_deinit();
    ready=false; free(rgb); rgb=nullptr; free(jpeg_copy); jpeg_copy=nullptr; jpeg_len=0; jpeg_ms=-1;
}
const uint8_t *camera_last_jpeg(size_t &len, int64_t &ms) {
    len=jpeg_len; ms=jpeg_ms; return jpeg_len?jpeg_copy:nullptr;
}
esp_err_t camera_start(int profile) {
    camera_stop();
    if(profile!=1 && profile!=2) return ESP_ERR_INVALID_ARG;
    camera_config_t c{};
    c.pin_pwdn=profile==1?32:-1; c.pin_reset=-1;
    c.pin_xclk=profile==1?0:21; c.pin_sccb_sda=26; c.pin_sccb_scl=27;
    c.pin_d7=35; c.pin_d6=34; c.pin_d5=39; c.pin_d4=36;
    c.pin_d3=profile==1?21:19; c.pin_d2=profile==1?19:18;
    c.pin_d1=profile==1?18:5; c.pin_d0=profile==1?5:4;
    c.pin_vsync=25; c.pin_href=23; c.pin_pclk=22;
    c.xclk_freq_hz=20000000; c.ledc_timer=LEDC_TIMER_0; c.ledc_channel=LEDC_CHANNEL_0;
    // QVGA: a weekly organizer in view leaves each compartment about 45 x 70 pixels.
    c.pixel_format=PIXFORMAT_JPEG; c.frame_size=FRAMESIZE_QVGA;
    c.jpeg_quality=6; c.fb_count=1;
    if(!esp_psram_is_initialized()) return ESP_ERR_NO_MEM;
    c.fb_location=CAMERA_FB_IN_PSRAM; c.grab_mode=CAMERA_GRAB_WHEN_EMPTY;
    esp_err_t err=esp_camera_init(&c);
    if(err!=ESP_OK) return err;
    ready=true;
    // Decoder output and photo copy in PSRAM: internal RAM is needed by Wi-Fi and DMA.
    rgb=static_cast<uint8_t*>(heap_caps_malloc(auditor::W*auditor::H*3,MALLOC_CAP_SPIRAM));
    jpeg_copy=static_cast<uint8_t*>(heap_caps_malloc(JPEG_MAX,MALLOC_CAP_SPIRAM));
    if(!rgb || !jpeg_copy) { camera_stop(); return ESP_ERR_NO_MEM; }
    vTaskDelay(pdMS_TO_TICKS(300));
    for(int i=0;i<4;++i) { auto *fb=esp_camera_fb_get(); if(!fb) { camera_stop(); return ESP_FAIL; } esp_camera_fb_return(fb); }
    return ESP_OK;
}
// 5 x 7 glyphs for the weekday labels (bit 4 = leftmost column).
static const uint8_t *glyph(char c) {
    static const struct { char c; uint8_t rows[7]; } font[]={
        {'A',{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}}, {'B',{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}},
        {'D',{0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}}, {'E',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}},
        {'G',{0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}}, {'I',{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}},
        {'M',{0x11,0x1B,0x15,0x15,0x11,0x11,0x11}}, {'O',{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}},
        {'Q',{0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}}, {'R',{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
        {'S',{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}}, {'T',{0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
        {'U',{0x11,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'X',{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}},
    };
    for(const auto &g:font) if(g.c==c) return g.rows;
    return nullptr;
}
static void fill(int x0,int y0,int w,int h,uint8_t v) {
    for(int y=std::max(0,y0);y<std::min(auditor::H,y0+h);++y)
        for(int x=std::max(0,x0);x<std::min(auditor::W,x0+w);++x) { uint8_t *p=rgb+3*(y*auditor::W+x); p[0]=p[1]=p[2]=v; }
}
// White text on a black tag next to the compartment: above or below it when compartments sit side
// by side (taller than wide), left or right when they are stacked; inside its top edge if no room.
static void label(const auditor::Roi &q, const char *text) {
    int n=int(strlen(text)), s=2;
    auto tag_w=[&](int k){ return n*6*k-k+4; }; auto tag_h=[&](int k){ return 7*k+4; };
    bool tall=q.h>=q.w;
    if(tall ? tag_w(2)>q.w+8 : tag_h(2)>q.h+8) s=1;
    int w=tag_w(s), h=tag_h(s), x, y;
    if(tall) {
        x=q.x+q.w/2-w/2;
        y=q.y-h-2>=0 ? q.y-h-2 : q.y+q.h+2+h<=auditor::H ? q.y+q.h+2 : q.y+2;
    } else {
        y=q.y+q.h/2-h/2;
        x=q.x-w-2>=0 ? q.x-w-2 : q.x+q.w+2+w<=auditor::W ? q.x+q.w+2 : q.x+2;
    }
    x=std::clamp(x,0,auditor::W-w); y=std::clamp(y,0,auditor::H-h);
    fill(x,y,w,h,0);
    for(int i=0;i<n;++i) {
        const uint8_t *g=glyph(text[i]); if(!g) continue;
        for(int r=0;r<7;++r) for(int c=0;c<5;++c)
            if(g[r]&(0x10>>c)) fill(x+2+i*6*s+c*s,y+2+r*s,s,s,255);
    }
}
// Writes each compartment's label on the last photo and re-encodes it. Runs on the main task,
// like camera_gray(), so `rgb` is free to reuse.
uint8_t *camera_labeled_jpeg(const auditor::Roi *boxes, const char *const *labels, int count, size_t &len) {
    len=0;
    if(!ready || !jpeg_len || !boxes || !labels || count<=0) return nullptr;
    esp_jpeg_image_cfg_t jpeg{};
    jpeg.indata=jpeg_copy; jpeg.indata_size=jpeg_len;
    jpeg.outbuf=rgb; jpeg.outbuf_size=auditor::W*auditor::H*3;
    jpeg.out_format=JPEG_IMAGE_FORMAT_RGB888; jpeg.out_scale=JPEG_IMAGE_SCALE_0;
    esp_jpeg_image_output_t info{};
    if(esp_jpeg_get_image_info(&jpeg,&info)!=ESP_OK || info.width!=auditor::W || info.height!=auditor::H ||
       esp_jpeg_decode(&jpeg,&info)!=ESP_OK) return nullptr;
    for(int i=0;i<count;++i) if(auditor::configured(boxes[i]) && labels[i]) label(boxes[i],labels[i]);
    // fmt2jpg reads PIXFORMAT_RGB888 as B,G,R; esp_jpeg wrote R,G,B.
    for(int i=0;i<auditor::W*auditor::H;++i) std::swap(rgb[3*i],rgb[3*i+2]);
    uint8_t *out=nullptr;
    if(!fmt2jpg(rgb,auditor::W*auditor::H*3,auditor::W,auditor::H,PIXFORMAT_RGB888,85,&out,&len) || !out) { len=0; return nullptr; }
    return out; // caller frees
}
bool camera_gray(uint8_t *out) {
    if(!ready || !out) return false;
    // First buffer can predate the command; discard it before every observation.
    auto *old=esp_camera_fb_get(); if(!old) return false; esp_camera_fb_return(old);
    auto *fb=esp_camera_fb_get(); if(!fb) return false;
    esp_jpeg_image_cfg_t jpeg{};
    jpeg.indata=fb->buf; jpeg.indata_size=fb->len;
    jpeg.outbuf=rgb; jpeg.outbuf_size=auditor::W*auditor::H*3;
    jpeg.out_format=JPEG_IMAGE_FORMAT_RGB888; jpeg.out_scale=JPEG_IMAGE_SCALE_0;
    esp_jpeg_image_output_t info{};
    bool ok=fb->format==PIXFORMAT_JPEG && fb->width==auditor::W && fb->height==auditor::H &&
        esp_jpeg_get_image_info(&jpeg,&info)==ESP_OK && info.width==auditor::W && info.height==auditor::H &&
        info.output_len<=jpeg.outbuf_size && esp_jpeg_decode(&jpeg,&info)==ESP_OK;
    if(ok && fb->len<=JPEG_MAX) { memcpy(jpeg_copy,fb->buf,fb->len); jpeg_len=fb->len; jpeg_ms=esp_timer_get_time()/1000; }
    esp_camera_fb_return(fb);
    if(ok) for(int i=0;i<auditor::W*auditor::H;++i)
        out[i]=(77u*rgb[3*i]+150u*rgb[3*i+1]+29u*rgb[3*i+2])>>8; // esp_jpeg RGB888, no byte swap
    return ok;
}
