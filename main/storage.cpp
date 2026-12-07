#include "storage.hpp"
#include "nvs.h"
#include <cstdio>
#include <cstring>

namespace {
// 3: one compartment, 160x120 frame; 4: one ROI and one empty reference per weekday, 320x240 frame;
// 5: weekdays chosen by the caregiver. References keep their own version: 5 did not change them.
constexpr uint32_t VERSION=5, REF_VERSION=4;
// Same-build blob layout guarded by version, size and checksum. Bump on schema change.
struct Record { uint32_t version; auditor::Settings settings; uint32_t crc; };
// One key per compartment: calibrating or clearing a day rewrites ~1.2 KB, not the whole week.
struct Reference { uint32_t version; auditor::Calibration calibration; uint32_t crc; };
// Version 3 layout, read once so an update keeps profile, schedule and the compartment position.
struct SettingsV3 {
    struct { int x, y, w, h; } roi; int hour, minute, window_s, interval_s, confirmations;
    float change, margin, context_distance, stability; int min_cells, profile, late_s; bool enabled;
};
// Version 4 layout: the current one without `days` (every day checked).
struct SettingsV4 {
    auditor::Roi rois[auditor::DAYS]; int hour, minute, window_s, interval_s, confirmations;
    float change, margin, context_distance, stability; int min_cells, profile, late_s; bool enabled;
};
struct RecordV4 { uint32_t version; SettingsV4 settings; uint32_t crc; };
struct SampleV3 { uint8_t roi[1024], context[192]; uint16_t context_count; bool quality; };
struct RecordV3 { uint32_t version; SettingsV3 settings; struct { SampleV3 empty; float noise; bool has_empty; } calibration; uint32_t crc; };
uint32_t checksum(const void *ptr, size_t n) {
    auto *p=static_cast<const uint8_t*>(ptr); uint32_t h=2166136261u;
    while(n--) { h^=*p++; h*=16777619u; } return h;
}
void key(char (&out)[8], int day) { snprintf(out,sizeof(out),"cal%d",day); }
esp_err_t write(const char *name, const void *data, size_t n) {
    nvs_handle_t h; esp_err_t e=nvs_open("auditor",NVS_READWRITE,&h);
    if(e!=ESP_OK) return e;
    e=data?nvs_set_blob(h,name,data,n):nvs_erase_key(h,name);
    if(e==ESP_ERR_NVS_NOT_FOUND) e=ESP_OK; // erasing a key that was never written
    if(e==ESP_OK) e=nvs_commit(h);
    nvs_close(h); return e;
}
// The v3 ROI was in 160x120 pixels; the same compartment, now checked every day.
esp_err_t migrate(nvs_handle_t h, size_t n, auditor::Settings &s, auditor::Calibration *c) {
    static RecordV3 old;
    esp_err_t e=nvs_get_blob(h,"config",&old,&n);
    if(e!=ESP_OK) return e;
    if(old.version!=3 || old.crc!=checksum(&old,offsetof(RecordV3,crc))) return ESP_ERR_INVALID_STATE;
    auditor::Settings next; const auto &o=old.settings;
    for(auto &r:next.rois) r={o.roi.x*2,o.roi.y*2,o.roi.w*2,o.roi.h*2};
    next.hour=o.hour; next.minute=o.minute; next.window_s=o.window_s; next.interval_s=o.interval_s;
    next.confirmations=o.confirmations; next.change=o.change; next.margin=o.margin;
    next.context_distance=o.context_distance; next.stability=o.stability; // min_cells: new meaning, default
    next.profile=o.profile; next.late_s=o.late_s; next.enabled=o.enabled;
    if(!auditor::valid(next)) return ESP_ERR_INVALID_STATE;
    s=next; for(int d=0;d<auditor::DAYS;++d) c[d]=auditor::Calibration{}; // new resolution: recalibrate
    return ESP_OK;
}
}
esp_err_t save_settings(const auditor::Settings &s) {
    if(!auditor::valid(s)) return ESP_ERR_INVALID_ARG;
    Record r{}; r.version=VERSION; r.settings=s;
    r.crc=checksum(&r,offsetof(Record,crc));
    return write("config",&r,sizeof(r));
}
esp_err_t save_calibration(int day, const auditor::Calibration &c) {
    if(day<0 || day>=auditor::DAYS) return ESP_ERR_INVALID_ARG;
    char name[8]; key(name,day);
    if(!c.has_empty) return write(name,nullptr,0);
    static Reference r; r=Reference{}; r.version=REF_VERSION; r.calibration=c;
    r.crc=checksum(&r,offsetof(Reference,crc));
    return write(name,&r,sizeof(r));
}
esp_err_t load_settings(auditor::Settings &s, auditor::Calibration *c) {
    nvs_handle_t h; esp_err_t e=nvs_open("auditor",NVS_READONLY,&h);
    if(e!=ESP_OK) return e;
    size_t n=0; e=nvs_get_blob(h,"config",nullptr,&n);
    if(e==ESP_OK && n==sizeof(RecordV3)) { e=migrate(h,n,s,c); nvs_close(h); return e; }
    if(e==ESP_OK && n==sizeof(RecordV4)) {
        // Same fields plus `days`: keep everything, references included; every day stays checked.
        static RecordV4 old; e=nvs_get_blob(h,"config",&old,&n);
        if(e==ESP_OK && (old.version!=4 || old.crc!=checksum(&old,offsetof(RecordV4,crc)))) e=ESP_ERR_INVALID_STATE;
        if(e!=ESP_OK) { nvs_close(h); return e; }
        const auto &o=old.settings; auditor::Settings next;
        for(int d=0;d<auditor::DAYS;++d) next.rois[d]=o.rois[d];
        next.hour=o.hour; next.minute=o.minute; next.window_s=o.window_s; next.interval_s=o.interval_s;
        next.confirmations=o.confirmations; next.change=o.change; next.margin=o.margin;
        next.context_distance=o.context_distance; next.stability=o.stability; next.min_cells=o.min_cells;
        next.profile=o.profile; next.late_s=o.late_s; next.enabled=o.enabled;
        if(!auditor::valid(next)) { nvs_close(h); return ESP_ERR_INVALID_STATE; }
        s=next;
    } else {
        static Record r; n=sizeof(r); if(e==ESP_OK) e=nvs_get_blob(h,"config",&r,&n);
        if(e!=ESP_OK) { nvs_close(h); return e; }
        if(n!=sizeof(r) || r.version!=VERSION || r.crc!=checksum(&r,offsetof(Record,crc)) || !auditor::valid(r.settings)) {
            nvs_close(h); return ESP_ERR_INVALID_STATE;
        }
        s=r.settings;
    }
    // A missing or damaged reference only uncalibrates that day.
    static Reference ref;
    for(int d=0;d<auditor::DAYS;++d) {
        char name[8]; key(name,d); n=sizeof(ref); c[d]=auditor::Calibration{};
        if(nvs_get_blob(h,name,&ref,&n)==ESP_OK && n==sizeof(ref) && ref.version==REF_VERSION &&
           ref.crc==checksum(&ref,offsetof(Reference,crc))) c[d]=ref.calibration;
    }
    nvs_close(h); return ESP_OK;
}
