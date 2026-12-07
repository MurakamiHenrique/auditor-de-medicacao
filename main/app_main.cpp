#include "auditor.hpp"
#include "camera.hpp"
#include "events.hpp"
#include "network.hpp"
#include "notify.hpp"
#include "storage.hpp"
#include "cJSON.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "nvs_flash.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/time.h>

using namespace auditor;
namespace {
Settings settings;
Calibration calibrations[DAYS]; // empty reference of each weekday's compartment
Cycle cycle;
int cycle_day=-1; // compartment of the armed or last window
enum class Clock { None, Manual, Sntp };
Clock clock_source=Clock::None;
bool camera_ready=false, storage_ready=false, network_ready=false;
bool resume_today=true; // boot/config may resume today's open window; a finished cycle may not
bool demo=false, resumed=false, boot_notified=false, was_connected=false;
State last_result=State::Idle;
int64_t last_result_epoch=0, last_camera_retry=0;
QueueHandle_t commands;
struct Command { char text[512]; };
// Two consecutive grey frames in PSRAM: every compartment is judged on the same pair.
uint8_t *frames[2]={};
const char *const DAY_SHORT[DAYS]={"dom","seg","ter","qua","qui","sex","sáb"};
const char *const DAY_LONG[DAYS]={"domingo","segunda-feira","terça-feira","quarta-feira","quinta-feira","sexta-feira","sábado"};

bool clock_valid() { return clock_source!=Clock::None; }
const char *clock_name() { return clock_source==Clock::Sntp?"sntp":clock_source==Clock::Manual?"manual":"none"; }
bool day_ok(int d) { return d>=0 && d<DAYS; }
// A day is checked only with a compartment marked and its empty reference saved.
bool usable(int d) { return day_ok(d) && configured(settings.rois[d]) && calibrated(calibrations[d],settings); }
unsigned usable_days() { unsigned m=0; for(int d=0;d<DAYS;++d) if(usable(d)) m|=1u<<d; return m; }
// Days the schedule checks: chosen by the caregiver and with a calibrated compartment.
unsigned scheduled_days() { return usable_days()&unsigned(settings.days); }
bool ready() { return clock_valid() && camera_ready && scheduled_days(); }
void local_now(int64_t &seconds, int &weekday) {
    time_t t=time(nullptr); tm local{}; localtime_r(&t,&local);
    seconds=local.tm_hour*3600+local.tm_min*60+local.tm_sec; weekday=local.tm_wday;
}
int today() { int64_t s; int d; local_now(s,d); return d; }
// "seg ter qua" for the days in `mask`, or "nenhum".
void days_text(char *out, size_t n, unsigned mask) {
    size_t k=0; out[0]='\0';
    for(int d=0;d<DAYS;++d) if((mask&(1u<<d)) && k<n) k+=snprintf(out+k,n-k,"%s%s",k?" ":"",DAY_SHORT[d]);
    if(!k) snprintf(out,n,"nenhum");
}
// Wall-clock epoch for a monotonic instant; 0 without valid time.
int64_t epoch_at(int64_t ms) { return clock_valid()?int64_t(time(nullptr))+(ms-mono())/1000:0; }
void clock_text(char *out, size_t n, int64_t epoch, const char *format) {
    time_t t=time_t(epoch); tm local{}; localtime_r(&t,&local); strftime(out,n,format,&local);
}
const char *reset_text() {
    switch(esp_reset_reason()) {
        case ESP_RST_POWERON: return "energia ligada";
        case ESP_RST_BROWNOUT: return "queda de tensão (brownout): verifique a fonte";
        case ESP_RST_PANIC: return "erro de software";
        case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT: return "watchdog";
        case ESP_RST_SW: return "reinício por software";
        case ESP_RST_EXT: return "pino de reset";
        default: return "outro";
    }
}
void reply(cJSON *request, bool ok, const char *message) {
    auto *j=event("reply"); auto *id=cJSON_GetObjectItemCaseSensitive(request,"id");
    if(cJSON_IsNumber(id)) cJSON_AddNumberToObject(j,"id",id->valuedouble);
    cJSON_AddBoolToObject(j,"ok",ok); cJSON_AddStringToObject(j,"message",message); emit(j);
}
void status() {
    auto *j=event("status");
    int64_t now=mono();
    cJSON_AddStringToObject(j,"state",name(cycle.state));
    cJSON_AddStringToObject(j,"last_result",name(last_result));
    cJSON_AddNumberToObject(j,"last_result_epoch",double(last_result_epoch));
    cJSON_AddBoolToObject(j,"demo",demo);
    cJSON_AddBoolToObject(j,"clock_valid",clock_valid());
    cJSON_AddStringToObject(j,"clock_source",clock_name());
    cJSON_AddBoolToObject(j,"camera_ready",camera_ready);
    cJSON_AddBoolToObject(j,"storage_ready",storage_ready);
    cJSON_AddBoolToObject(j,"calibrated",usable_days()!=0);
    cJSON_AddNumberToObject(j,"day",cycle_day);
    auto *days=cJSON_AddArrayToObject(j,"days");
    for(int d=0;d<DAYS;++d) {
        auto *o=cJSON_CreateObject();
        cJSON_AddBoolToObject(o,"configured",configured(settings.rois[d]));
        cJSON_AddBoolToObject(o,"calibrated",usable(d));
        cJSON_AddNumberToObject(o,"noise",calibrations[d].noise);
        cJSON_AddNumberToObject(o,"threshold",cell_threshold(calibrations[d],settings));
        cJSON_AddItemToArray(days,o);
    }
    cJSON_AddBoolToObject(j,"wifi_configured",network_configured());
    cJSON_AddBoolToObject(j,"wifi_connected",network_connected());
    cJSON_AddNumberToObject(j,"rssi",network_rssi());
    cJSON_AddBoolToObject(j,"telegram_configured",notify_configured());
    cJSON_AddNumberToObject(j,"notify_pending",notify_pending());
    cJSON_AddNumberToObject(j,"notify_last_status",notify_last_status());
    cJSON_AddNumberToObject(j,"heap",esp_get_free_heap_size());
    cJSON_AddNumberToObject(j,"min_heap",esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(j,"internal_heap",heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(j,"internal_block",heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    bool pending=cycle.state==State::Armed || cycle.sampling(now);
    cJSON_AddNumberToObject(j,"start_ms",pending?double(cycle.start()):0);
    cJSON_AddNumberToObject(j,"deadline_ms",pending?double(cycle.deadline()):0);
    cJSON_AddNumberToObject(j,"late_deadline_ms",pending?double(cycle.late_deadline()):0);
    cJSON_AddNumberToObject(j,"next_epoch",cycle.state==State::Armed?double(epoch_at(cycle.start())):0);
    auto *s=cJSON_AddObjectToObject(j,"settings");
    cJSON_AddNumberToObject(s,"profile",settings.profile);
    cJSON_AddBoolToObject(s,"enabled",settings.enabled);
    cJSON_AddNumberToObject(s,"days",settings.days);
    cJSON_AddNumberToObject(s,"hour",settings.hour); cJSON_AddNumberToObject(s,"minute",settings.minute);
    cJSON_AddNumberToObject(s,"window_s",settings.window_s); cJSON_AddNumberToObject(s,"interval_s",settings.interval_s);
    cJSON_AddNumberToObject(s,"late_s",settings.late_s);
    cJSON_AddNumberToObject(s,"confirmations",settings.confirmations);
    cJSON_AddNumberToObject(s,"change",settings.change); cJSON_AddNumberToObject(s,"margin",settings.margin);
    cJSON_AddNumberToObject(s,"min_cells",settings.min_cells);
    cJSON_AddNumberToObject(s,"context_distance",settings.context_distance); cJSON_AddNumberToObject(s,"stability",settings.stability);
    auto *rois=cJSON_AddArrayToObject(s,"rois");
    for(const auto &r:settings.rois) { int a[]={r.x,r.y,r.w,r.h}; cJSON_AddItemToArray(rois,cJSON_CreateIntArray(a,4)); }
    emit(j);
}
// Weekday and date in Portuguese ("sáb 12/10"); newlib only knows English names.
void day_text(char *out, size_t n, int64_t epoch) {
    time_t t=time_t(epoch); tm local{}; localtime_r(&t,&local);
    snprintf(out,n,"%s %02d/%02d",DAY_SHORT[local.tm_wday%DAYS],local.tm_mday,local.tm_mon+1);
}
// Sends `text` with the last photo if it was taken at or after `since`, with the weekday written
// next to each marked compartment; falls back to the plain photo if the re-encode fails.
bool send_photo(const char *text, int64_t since) {
    static const char *const TAGS[DAYS]={"DOM","SEG","TER","QUA","QUI","SEX","SAB"};
    size_t len=0; int64_t taken=-1;
    const uint8_t *jpeg=camera_last_jpeg(len,taken);
    if(!jpeg || taken<since) return notify_send(text);
    size_t labeled_len=0;
    uint8_t *labeled=camera_labeled_jpeg(settings.rois.data(),TAGS,DAYS,labeled_len);
    bool ok=labeled?notify_send(text,labeled,labeled_len):notify_send(text,jpeg,len);
    free(labeled); return ok;
}
// Messages use Telegram HTML (<b>, <i>) and only text generated here, so nothing needs escaping.
// Every message carries the photo of the last reading, never one older than the current window.
void send_result(State state) {
    char hm[8], dose[48], at[8], text[500];
    clock_text(hm,sizeof(hm),epoch_at(cycle.start()),"%H:%M");
    if(!resumed && !demo) snprintf(hm,sizeof(hm),"%02d:%02d",settings.hour,settings.minute);
    snprintf(dose,sizeof(dose),"de <b>%s</b>, %s",day_ok(cycle_day)?DAY_LONG[cycle_day]:"hoje",hm);
    clock_text(at,sizeof(at),epoch_at(mono()),"%H:%M");
    const char *test=demo?"\U0001f9ea <i>Teste de demonstração</i>\n":"";
    const char *note=resumed?"\n↩️ <i>Janela retomada após reinício do aparelho.</i>":"";
    switch(state) {
        case State::Removed:
            snprintf(text,sizeof(text),"%s✅ <b>Dose tomada</b>\n\U0001f48a Dose %s\n\U0001f552 Retirada confirmada às %s%s",
                     test,dose,at,note); break;
        case State::LateRemoved:
            snprintf(text,sizeof(text),"%s✅ <b>Dose tomada com atraso</b>\n\U0001f48a Dose %s\n\U0001f552 Retirada confirmada às %s",
                     test,dose,at); break;
        case State::NotLoaded:
            snprintf(text,sizeof(text),"%s⚠️ <b>Compartimento vazio no horário</b>\n\U0001f48a Dose %s\n"
                "\U0001f4ed A dose não foi reposta ou foi retirada antes da hora. Confira a foto.%s",test,dose,note);
            break;
        case State::Alert: {
            char later[120]="";
            if(settings.late_s) snprintf(later,sizeof(later),"\n\U0001f440 Continuo observando por mais %d min e aviso se ela for retirada.",
                                         std::max(1,settings.late_s/60));
            snprintf(text,sizeof(text),"%s\U0001f514 <b>Dose NÃO tomada</b>\n\U0001f48a Dose %s\n⏰ Ainda no compartimento às %s%s%s",
                     test,dose,at,later,note);
            break;
        }
        default:
            snprintf(text,sizeof(text),"%s❌ <b>Não foi possível verificar</b>\n\U0001f48a Dose %s\n"
                "\U0001f4f7 Sem imagem confiável (mão na frente, luz ou caixa fora do lugar). Confira a foto.%s",test,dose,note);
            break;
    }
    if(!send_photo(text,cycle.start())) { auto *j=event("notify"); cJSON_AddStringToObject(j,"error","Telegram nao configurado ou fila cheia"); emit(j); }
}
// The window opened: the caregiver sees that the schedule fired at the programmed time, with the
// photo of the first reading (the dose in place) when the window opened on a capture.
void send_start() {
    char dose[8], length[16], text[340];
    clock_text(dose,sizeof(dose),epoch_at(cycle.start()),"%H:%M");
    if(settings.window_s<120) snprintf(length,sizeof(length),"%d s",settings.window_s);
    else snprintf(length,sizeof(length),"%d min",settings.window_s/60);
    snprintf(text,sizeof(text),"%s⏰ <b>Hora da dose: %s</b>\n\U0001f4f7 Verificando o compartimento de <b>%s</b> por até %s.%s",
             demo?"\U0001f9ea <i>Teste de demonstração</i>\n":"",dose,day_ok(cycle_day)?DAY_LONG[cycle_day]:"hoje",length,
             resumed?"\n↩️ <i>Janela retomada após reinício do aparelho.</i>":"");
    send_photo(text,cycle.start());
}
void send_boot_notice() {
    char text[500], clock[48]="sem hora", next[48]="—", day[16], hm[8], active[40];
    days_text(active,sizeof(active),scheduled_days());
    if(clock_valid()) {
        int64_t now=epoch_at(mono());
        day_text(day,sizeof(day),now); clock_text(hm,sizeof(hm),now,"%H:%M");
        snprintf(clock,sizeof(clock),"%s, %s (%s)",day,hm,clock_source==Clock::Sntp?"internet":"ajuste manual");
    }
    if(cycle.state==State::Armed) {
        int64_t at=epoch_at(cycle.start());
        day_text(day,sizeof(day),at); clock_text(hm,sizeof(hm),at,"%H:%M");
        snprintf(next,sizeof(next),"%s às %s",day,hm);
    }
    const char *missing=!clock_valid()?"sem hora (confira o Wi-Fi)":!camera_ready?"câmera indisponível":
        !usable_days()?"nenhum compartimento calibrado (marque os dias e calibre o VAZIO)":
        !scheduled_days()?"nenhum dia da semana escolhido na agenda":!settings.enabled?"agenda desativada":nullptr;
    if(missing) snprintf(text,sizeof(text),"\U0001f50c <b>Auditor ligado</b>\n\U0001f552 Relógio: %s\n\U0001f501 Motivo: %s\n⚠️ <b>Atenção:</b> %s",
                         clock,reset_text(),missing);
    else snprintf(text,sizeof(text),"\U0001f50c <b>Auditor ligado</b>\n\U0001f552 Relógio: %s\n\U0001f501 Motivo: %s\n"
                  "\U0001f5d3 Dias verificados: %s\n✅ Pronto. Próxima verificação: <b>%s</b>",clock,reset_text(),active,next);
    notify_send(text);
}
void report_transition(State old) {
    if(old==cycle.state) return;
    auto *j=event("transition"); cJSON_AddStringToObject(j,"from",name(old));
    cJSON_AddStringToObject(j,"state",name(cycle.state)); cJSON_AddNumberToObject(j,"day",cycle_day);
    cJSON_AddBoolToObject(j,"demo",demo); cJSON_AddBoolToObject(j,"resumed",resumed); emit(j);
    if(cycle.state==State::Monitoring) send_start();
    if(notifiable(cycle.state)) {
        last_result=cycle.state; last_result_epoch=epoch_at(mono());
        send_result(cycle.state);
    }
    status();
}
// Arms the next daily window whenever nothing is pending.
void schedule() {
    int64_t now=mono();
    if(!settings.enabled || !ready() || !cycle.finished(now)) return;
    int64_t seconds, offset; int weekday, day;
    local_now(seconds,weekday);
    if(!next_check(seconds,weekday,scheduled_days(),resume_today,settings,offset,day)) return;
    int64_t start=now+offset*1000, end=start+int64_t(settings.window_s)*1000;
    if(cycle.arm(now,std::max(start,now),end,settings)) {
        cycle_day=day; resumed=offset<0; demo=false; resume_today=false; status();
    }
}
// Configuration changed: drop a waiting window so schedule() recomputes it.
void reschedule() { if(!cycle.sampling(mono())) { cycle.cancel(); resume_today=true; demo=false; } }
bool capture(int i) { return camera_ready && frames[i] && camera_gray(frames[i]); }
bool capture_pair() { return capture(0) && capture(1); }
// Judges compartment `day` on the last frame pair; motion between the two frames means unknown.
Result observe_day(int day, bool captured, int64_t started) {
    Sample a,b; Result r;
    captured=captured && extract(frames[0],W*H,settings,day,a) && extract(frames[1],W*H,settings,day,b);
    float motion_roi=captured?distance(a.roi.data(),b.roi.data(),N):255;
    float motion_context=captured?context_distance(a,b):255;
    bool stable=captured && motion_roi<=settings.stability && motion_context<=settings.stability;
    if(stable) r=classify(b,calibrations[day],settings);
    auto *j=event("observation");
    cJSON_AddNumberToObject(j,"day",day);
    cJSON_AddStringToObject(j,"label",name(r.label));
    cJSON_AddBoolToObject(j,"captured",captured); cJSON_AddBoolToObject(j,"stable",stable);
    cJSON_AddNumberToObject(j,"blob",r.change.blob); cJSON_AddNumberToObject(j,"cells",r.change.cells);
    cJSON_AddNumberToObject(j,"min_cells",settings.min_cells);
    cJSON_AddNumberToObject(j,"change",r.change.top); cJSON_AddNumberToObject(j,"threshold",r.threshold);
    cJSON_AddNumberToObject(j,"offset",r.change.offset); cJSON_AddNumberToObject(j,"distance_context",r.context);
    cJSON_AddNumberToObject(j,"motion_roi",motion_roi); cJSON_AddNumberToObject(j,"motion_context",motion_context);
    cJSON_AddNumberToObject(j,"duration_ms",double(mono()-started)); emit(j); return r;
}
Result observation(int day) { int64_t start=mono(); bool captured=capture_pair(); return observe_day(day,captured,start); }
// Fills `why` with the failed check and its measured values.
// Test reading sent to the caregiver chat, with the photo that was just analysed.
// One line per compartment read; `results[d]` is meaningful for the days in `mask`.
bool send_sample(const Result *results, unsigned mask, int64_t since, const char *title, const char *footer=nullptr) {
    char at[8], text[500];
    clock_text(at,sizeof(at),epoch_at(mono()),"%H:%M");
    size_t k=snprintf(text,sizeof(text),"%s · %s",title,at);
    bool unknown=false;
    for(int d=0;d<DAYS && k<sizeof(text);++d) {
        if(!(mask&(1u<<d))) continue;
        const Result &r=results[d];
        unknown=unknown || r.label==Observation::Unknown;
        if(r.label==Observation::Present)
            k+=snprintf(text+k,sizeof(text)-k,"\n\U0001f48a %s: <b>dose presente</b> (%d células)",DAY_LONG[d],r.change.blob);
        else k+=snprintf(text+k,sizeof(text)-k,r.label==Observation::Empty?"\n\U0001f4ed %s: vazio":"\n❔ %s: inconclusivo",DAY_LONG[d]);
    }
    if(unknown && k<sizeof(text))
        k+=snprintf(text+k,sizeof(text)-k,"\n<i>Inconclusivo: imagem instável, escura, cena ou luz diferente da calibração.</i>");
    if(footer && k<sizeof(text)) snprintf(text+k,sizeof(text)-k,"\n%s",footer);
    return send_photo(text,since);
}
// "Próxima verificação: sex 13/11 às 08:00", or why there is none.
void next_text(char *out, size_t n) {
    char day[16], hm[8];
    if(cycle.state==State::Armed) {
        int64_t at=epoch_at(cycle.start());
        day_text(day,sizeof(day),at); clock_text(hm,sizeof(hm),at,"%H:%M");
        snprintf(out,n,"\U0001f5d3 Próxima verificação: <b>%s às %s</b> (%s)",day,hm,day_ok(cycle_day)?DAY_LONG[cycle_day]:"—");
    } else if(cycle.sampling(mono())) snprintf(out,n,"\U0001f4f7 Verificando agora o compartimento de <b>%s</b>",day_ok(cycle_day)?DAY_LONG[cycle_day]:"hoje");
    else snprintf(out,n,"\U0001f5d3 Sem verificação agendada%s",!clock_valid()?" (sem hora: confira o Wi-Fi)":
                  !scheduled_days()?" (nenhum dia calibrado e escolhido)":!settings.enabled?" (lembretes pausados)":"");
}
const char *result_text(State s) {
    switch(s) {
        case State::Removed: return "✅ dose tomada"; case State::LateRemoved: return "✅ dose tomada com atraso";
        case State::NotLoaded: return "⚠️ compartimento vazio no horário"; case State::Alert: return "\U0001f514 dose não tomada";
        case State::Fault: return "❌ não foi possível verificar"; default: return "—";
    }
}
// The caregiver asked the bot: /foto reads every calibrated compartment and sends the photo now;
// /estado tells the next check and the last result. Runs between samples in the main loop.
void answer_request() {
    Request r=notify_take_request();
    if(r==Request::None) return;
    char next[160], text[500];
    next_text(next,sizeof(next));
    if(r==Request::Photo) {
        unsigned days=usable_days(); int64_t since=mono();
        bool captured=capture_pair();
        static Result results[DAYS];
        for(int d=0;d<DAYS;++d) results[d]=(days&(1u<<d))?observe_day(d,captured,since):Result{};
        if(!captured) { notify_send("\U0001f4f7 Não consegui tirar a foto agora: câmera indisponível."); return; }
        send_sample(results,days,since,"\U0001f4f7 <b>Porta-comprimidos agora</b>",next);
    } else if(r==Request::Status) {
        char last[96]="—", active[40];
        days_text(active,sizeof(active),scheduled_days());
        if(last_result!=State::Idle) {
            char day[16], hm[8]; day_text(day,sizeof(day),last_result_epoch); clock_text(hm,sizeof(hm),last_result_epoch,"%H:%M");
            snprintf(last,sizeof(last),"%s (%s, %s)",result_text(last_result),day,hm);
        }
        snprintf(text,sizeof(text),"ℹ️ <b>Auditor de Medicação</b>\n%s\n\U0001f553 Horário: %02d:%02d · dias: %s\n\U0001f4cb Último resultado: %s\n"
                 "\U0001f4f6 Wi-Fi %d dBm · envie /foto para ver a caixa",next,settings.hour,settings.minute,active,last,network_rssi());
        notify_send(text);
    } else {
        notify_send("\U0001f44b <b>Auditor de Medicação</b>\nEu aviso no horário da dose se ela foi tomada.\n\n"
                    "/foto — foto do porta-comprimidos agora, com a leitura de cada dia\n/estado — próxima verificação e último resultado");
    }
}
// PSRAM scratch for calibration: five frames of up to seven compartments do not fit the task stack.
struct Scratch { Feature frames[5][DAYS]; uint16_t sums[DAYS][N], guard[DAYS][GUARD]; Sample first[DAYS]; };
// Averages five stable frames of every compartment in `days`. Each reference gets the worst
// per-frame noise against its own average.
bool collect(unsigned days, Calibration *out, char *why, size_t n) {
    auto *w=static_cast<Scratch*>(heap_caps_calloc(1,sizeof(Scratch),MALLOC_CAP_SPIRAM));
    if(!w) { snprintf(why,n,"Sem memoria para calibrar"); return false; }
    bool ok=true; Sample current;
    for(int k=-1;k<5 && ok;++k) { // k=-1: first frame, the stability reference
        esp_task_wdt_reset();
        if(!capture(0)) { snprintf(why,n,"Camera sem imagem: confira perfil e cabo"); ok=false; break; }
        for(int d=0;d<DAYS && ok;++d) {
            if(!(days&(1u<<d))) continue;
            Sample &s=k<0?w->first[d]:current;
            if(!extract(frames[0],W*H,settings,d,s)) { snprintf(why,n,"Compartimento de %s sem regiao marcada",DAY_LONG[d]); ok=false; break; }
            if(!s.quality) { snprintf(why,n,"Imagem escura ou saturada: ajuste a iluminacao"); ok=false; break; }
            if(k<0) continue;
            float roi=distance(current.roi.data(),w->first[d].roi.data(),N), around=context_distance(current,w->first[d]);
            if(roi>settings.stability || around>settings.stability) {
                snprintf(why,n,"Cena mudou durante a calibracao (%s: ROI %.1f, entorno %.1f; limite %.0f): fixe camera e caixa e afaste as maos",
                         DAY_SHORT[d],roi,around,settings.stability);
                ok=false; break;
            }
            w->frames[k][d]=current.roi;
            for(int i=0;i<N;++i) w->sums[d][i]+=current.roi[i];
            for(int i=0;i<GUARD;++i) w->guard[d][i]+=current.context[i];
        }
        if(k>=0) vTaskDelay(pdMS_TO_TICKS(200));
    }
    for(int d=0;d<DAYS && ok;++d) {
        if(!(days&(1u<<d))) continue;
        Calibration &c=out[d]; c=Calibration{};
        for(int i=0;i<N;++i) c.empty.roi[i]=uint8_t(w->sums[d][i]/5);
        for(int i=0;i<GUARD;++i) c.empty.context[i]=uint8_t(w->guard[d][i]/5);
        c.empty.context_count=w->first[d].context_count; c.empty.quality=true;
        for(int k=0;k<5;++k) c.noise=std::max(c.noise,noise_level(w->frames[k][d],c.empty.roi));
        c.has_empty=true;
    }
    free(w); return ok;
}
// Optional "day" (0 = Sunday) keeps only that day in `mask`. False if malformed.
bool day_filter(cJSON *j, unsigned &mask) {
    auto *v=cJSON_GetObjectItemCaseSensitive(j,"day");
    if(!v) return true;
    if(!cJSON_IsNumber(v) || std::floor(v->valuedouble)!=v->valuedouble || !day_ok(int(v->valuedouble))) return false;
    mask&=1u<<int(v->valuedouble); return true;
}
bool number(cJSON *j,const char *key,int &out) {
    auto *v=cJSON_GetObjectItemCaseSensitive(j,key); if(!v) return true;
    if(!cJSON_IsNumber(v) || !std::isfinite(v->valuedouble) || v->valuedouble<-100000 || v->valuedouble>100000 || std::floor(v->valuedouble)!=v->valuedouble) return false;
    out=int(v->valuedouble); return true;
}
bool number(cJSON *j,const char *key,float &out) {
    auto *v=cJSON_GetObjectItemCaseSensitive(j,key); if(!v) return true;
    if(!cJSON_IsNumber(v) || !std::isfinite(v->valuedouble)) return false;
    out=float(v->valuedouble); return true;
}
bool flag(cJSON *j,const char *key,bool &out) {
    auto *v=cJSON_GetObjectItemCaseSensitive(j,key); if(!v) return true;
    if(!cJSON_IsBool(v)) return false;
    out=cJSON_IsTrue(v); return true;
}
const char *text(cJSON *j,const char *key) {
    auto *v=cJSON_GetObjectItemCaseSensitive(j,key);
    return cJSON_IsString(v)?v->valuestring:nullptr;
}
bool update(cJSON *j,Settings &s) {
    if(!number(j,"profile",s.profile) || !number(j,"hour",s.hour) || !number(j,"minute",s.minute) ||
       !number(j,"window_s",s.window_s) || !number(j,"interval_s",s.interval_s) || !number(j,"confirmations",s.confirmations) ||
       !number(j,"late_s",s.late_s) || !flag(j,"enabled",s.enabled) || !number(j,"days",s.days) ||
       !number(j,"change",s.change) || !number(j,"min_cells",s.min_cells) || !number(j,"margin",s.margin) ||
       !number(j,"context_distance",s.context_distance) || !number(j,"stability",s.stability)) return false;
    // "rois": seven [x,y,w,h] in camera pixels, Sunday first; [0,0,0,0] skips that day.
    auto *rois=cJSON_GetObjectItemCaseSensitive(j,"rois");
    if(rois) {
        if(!cJSON_IsArray(rois) || cJSON_GetArraySize(rois)!=DAYS) return false;
        for(int d=0;d<DAYS;++d) {
            auto *roi=cJSON_GetArrayItem(rois,d);
            if(!cJSON_IsArray(roi) || cJSON_GetArraySize(roi)!=4) return false;
            int a[4];
            for(int i=0;i<4;++i) { auto *v=cJSON_GetArrayItem(roi,i);
                if(!cJSON_IsNumber(v) || v->valuedouble<0 || v->valuedouble>W || std::floor(v->valuedouble)!=v->valuedouble) return false;
                a[i]=int(v->valuedouble);
            }
            s.rois[d]={a[0],a[1],a[2],a[3]};
        }
    }
    return valid(s);
}
// Half-resolution preview (160x120, 25 KiB of base64): a full frame would take ~9 s at 115200 baud.
// The panel multiplies its coordinates by `scale` to mark compartments in camera pixels.
void snapshot(cJSON *req) {
    constexpr int PW=W/2, PH=H/2, SIZE=PW*PH, CODED=SIZE*4/3+8;
    if(!capture(0)) { reply(req,false,"Falha de captura"); return; }
    auto *preview=static_cast<uint8_t*>(malloc(SIZE+CODED));
    if(!preview) { reply(req,false,"Sem memoria"); return; }
    for(int y=0;y<PH;++y) for(int x=0;x<PW;++x) {
        const uint8_t *p=frames[0]+2*y*W+2*x;
        preview[y*PW+x]=uint8_t((p[0]+p[1]+p[W]+p[W+1]+2)/4);
    }
    auto *encoded=preview+SIZE; size_t len=0;
    int rc=mbedtls_base64_encode(encoded,CODED,&len,preview,SIZE);
    if(rc==0) {
        // Base64 contains no JSON metacharacters; avoid two extra 25 KiB copies.
        printf("{\"event\":\"image\",\"ms\":%lld,\"epoch\":%lld,\"width\":%d,\"height\":%d,\"scale\":2,\"gray_base64\":\"%s\"}\n",
               static_cast<long long>(mono()),static_cast<long long>(wall_clock_set()?time(nullptr):0),PW,PH,
               reinterpret_cast<char*>(encoded));
        fflush(stdout);
    }
    free(preview); reply(req,rc==0,rc==0?"Imagem USB enviada":"Erro base64");
}
// Diagnosis: the 32x32 cells of each calibrated compartment, now and in its empty reference, so the
// classifier can be studied on the PC with real images. One frame; nothing is saved.
void cells(cJSON *req) {
    unsigned days=usable_days();
    if(!day_filter(req,days) || !days) { reply(req,false,"Nenhum compartimento calibrado (ou day invalido)"); return; }
    if(!capture(0)) { reply(req,false,"Falha de captura"); return; }
    unsigned char now[N*4/3+8], ref[N*4/3+8], ctx[GUARD*4/3+8], ctx_ref[GUARD*4/3+8];
    for(int d=0;d<DAYS;++d) if(days&(1u<<d)) {
        Sample s; size_t n;
        if(!extract(frames[0],W*H,settings,d,s)) continue;
        const Sample &e=calibrations[d].empty;
        mbedtls_base64_encode(now,sizeof(now),&n,s.roi.data(),N);
        mbedtls_base64_encode(ref,sizeof(ref),&n,e.roi.data(),N);
        mbedtls_base64_encode(ctx,sizeof(ctx),&n,s.context.data(),s.context_count);
        mbedtls_base64_encode(ctx_ref,sizeof(ctx_ref),&n,e.context.data(),e.context_count);
        auto *j=event("cells"); cJSON_AddNumberToObject(j,"day",d);
        cJSON_AddNumberToObject(j,"noise",calibrations[d].noise);
        cJSON_AddStringToObject(j,"now",reinterpret_cast<char*>(now)); cJSON_AddStringToObject(j,"ref",reinterpret_cast<char*>(ref));
        cJSON_AddStringToObject(j,"context",reinterpret_cast<char*>(ctx)); cJSON_AddStringToObject(j,"context_ref",reinterpret_cast<char*>(ctx_ref));
        emit(j);
    }
    reply(req,true,"Celulas enviadas");
}
void handle(const char *input) {
    const char *end=nullptr;
    auto *j=cJSON_ParseWithOpts(input,&end,true);
    auto *cmd=cJSON_GetObjectItemCaseSensitive(j,"cmd");
    if(!cJSON_IsObject(j) || !cJSON_IsString(cmd)) { reply(j,false,"JSON invalido: use cmd"); cJSON_Delete(j); return; }
    const char *op=cmd->valuestring;
    if(!strcmp(op,"status")) { status(); reply(j,true,"Estado enviado"); }
    else if(!strcmp(op,"cancel")) {
        cycle.cancel(); demo=false; resume_today=false; status();
        reply(j,true,"Verificacao cancelada; a agenda diaria continua (use enabled=false para pausar)");
    }
    else if(cycle.sampling(mono())) reply(j,false,"Verificacao em andamento: apenas status ou cancel");
    else if(!strcmp(op,"time")) {
        auto *v=cJSON_GetObjectItemCaseSensitive(j,"epoch");
        if(!cJSON_IsNumber(v) || !std::isfinite(v->valuedouble) || v->valuedouble<1704067200 || v->valuedouble>4102444800 || std::floor(v->valuedouble)!=v->valuedouble)
            reply(j,false,"epoch deve ser inteiro Unix UTC entre 2024 e 2100");
        else if(clock_source==Clock::Sntp) reply(j,true,"Hora ja sincronizada por SNTP; ajuste manual ignorado");
        else {
            timeval tv{time_t(v->valuedouble),0};
            bool ok=settimeofday(&tv,nullptr)==0;
            if(ok) { clock_source=Clock::Manual; reschedule(); }
            reply(j,ok,"Relogio ajustado manualmente; SNTP substitui quando houver Wi-Fi");
        }
    }
    else if(!strcmp(op,"set")) {
        Settings next=settings;
        if(!update(j,next)) reply(j,false,"Parametros invalidos");
        else {
            // Any compartment moved: the context of every reference changed, so all are dropped.
            bool changed=next.profile!=settings.profile;
            for(int d=0;d<DAYS;++d) changed=changed || !same_roi(next.rois[d],settings.rois[d]);
            esp_err_t e=storage_ready?save_settings(next):ESP_ERR_INVALID_STATE;
            for(int d=0;d<DAYS && changed && e==ESP_OK;++d) e=save_calibration(d,Calibration{});
            if(e!=ESP_OK) reply(j,false,"Falha NVS; alteracoes nao aplicadas");
            else {
                bool restart=next.profile!=settings.profile || !camera_ready;
                settings=next; if(changed) for(auto &c:calibrations) c=Calibration{};
                reschedule();
                if(restart) camera_ready=camera_start(settings.profile)==ESP_OK;
                reply(j,true,camera_ready?"Salvo":"Salvo; camera indisponivel: confira perfil e cabo"); status();
            }
        }
    }
    else if(!strcmp(op,"calibrate")) {
        auto *label=text(j,"label");
        bool empty=label && !strcmp(label,"empty");
        unsigned marked=0; for(int d=0;d<DAYS;++d) if(configured(settings.rois[d])) marked|=1u<<d;
        unsigned days=empty?marked:usable_days();
        char why[320], list[40];
        if(!label || (strcmp(label,"present") && !empty)) reply(j,false,"label: present ou empty");
        else if(!day_filter(j,days)) reply(j,false,"day: 0 (domingo) a 6 (sabado)");
        else if(!days) reply(j,false,empty?"Marque os compartimentos e salve antes de calibrar":
                                           "Calibre o VAZIO dos compartimentos primeiro");
        else {
            static Calibration next[DAYS];
            for(int d=0;d<DAYS;++d) next[d]=calibrations[d];
            if(!collect(days,next,why,sizeof(why))) reply(j,false,why);
            else if(empty) {
                esp_err_t e=storage_ready?ESP_OK:ESP_ERR_INVALID_STATE;
                float noise=0, limit=0;
                for(int d=0;d<DAYS && e==ESP_OK;++d) if(days&(1u<<d)) {
                    e=save_calibration(d,next[d]);
                    if(e!=ESP_OK) break;
                    calibrations[d]=next[d]; noise=std::max(noise,next[d].noise);
                    limit=std::max(limit,cell_threshold(next[d],settings));
                }
                reschedule();
                days_text(list,sizeof(list),days);
                if(e!=ESP_OK) reply(j,false,"Falha ao salvar calibracao");
                else {
                    snprintf(why,sizeof(why),"Vazio salvo (%s): ruido ate %.0f, uma celula muda acima de %.0f niveis",list,noise,limit);
                    reply(j,true,why);
                }
                status();
            }
            // Checks the loaded organizer: nothing is saved, any dose in any position counts.
            else {
                unsigned present=0, vacant=0, unknown=0, light=0;
                for(int d=0;d<DAYS;++d) if(days&(1u<<d)) {
                    Result r=classify(next[d].empty,calibrations[d],settings);
                    unsigned bit=1u<<d;
                    if(r.label==Observation::Present) present|=bit;
                    else if(r.label==Observation::Empty) vacant|=bit;
                    else unknown|=bit;
                    if(r.context>settings.context_distance || std::abs(r.change.offset)>settings.context_distance) light|=bit;
                }
                char a[40], b[40], c[40];
                days_text(a,sizeof(a),present); days_text(b,sizeof(b),vacant); days_text(c,sizeof(c),unknown);
                snprintf(why,sizeof(why),"Com comprimido: %s | Vazios: %s | Inconclusivos: %s%s",a,b,c,
                         light?" (cena ou luz mudou desde o VAZIO: fixe camera e caixa e recalibre)":
                         unknown?" (comprimido pouco visivel: aproxime a camera ou use fundo que contraste)":"");
                reply(j,!unknown,why);
            }
        }
    }
    else if(!strcmp(op,"clear_calibration")) {
        unsigned days=(1u<<DAYS)-1;
        if(!day_filter(j,days)) reply(j,false,"day: 0 (domingo) a 6 (sabado)");
        else {
            esp_err_t e=storage_ready?ESP_OK:ESP_ERR_INVALID_STATE;
            for(int d=0;d<DAYS && e==ESP_OK;++d) if(days&(1u<<d)) {
                e=save_calibration(d,Calibration{});
                if(e==ESP_OK) calibrations[d]=Calibration{};
            }
            reschedule();
            reply(j,e==ESP_OK,e==ESP_OK?"Referencias removidas":"Falha NVS"); status();
        }
    }
    else if(!strcmp(op,"snapshot")) snapshot(j);
    else if(!strcmp(op,"cells")) cells(j);
    else if(!strcmp(op,"sample")) {
        bool telegram=false; unsigned days=usable_days();
        if(!flag(j,"notify",telegram)) reply(j,false,"notify deve ser true ou false");
        else if(!day_filter(j,days)) reply(j,false,"day: 0 (domingo) a 6 (sabado)");
        else if(!days) reply(j,false,"Nenhum compartimento calibrado");
        else {
            int64_t since=mono(); bool captured=capture_pair();
            static Result results[DAYS];
            for(int d=0;d<DAYS;++d) results[d]=(days&(1u<<d))?observe_day(d,captured,since):Result{};
            if(!telegram) reply(j,true,"Leitura registrada; nao altera a agenda");
            else if(send_sample(results,days,since,"\U0001f50e <b>Leitura de teste</b>")) reply(j,true,"Leitura registrada e enviada ao Telegram");
            else reply(j,false,"Leitura registrada, mas o Telegram nao esta configurado ou a fila esta cheia");
        }
    }
    else if(!strcmp(op,"arm")) {
        int delay_s=0;
        if(!number(j,"delay_s",delay_s) || delay_s<0 || delay_s>86400) reply(j,false,"delay_s entre 0 e 86400");
        else if(!delay_s) { reschedule(); schedule(); reply(j,cycle.state==State::Armed,
            cycle.state==State::Armed?"Agenda diaria recalculada":"Configure hora, camera, calibracao e agenda ativa"); }
        else {
            // Today's compartment unless "day" names another one.
            unsigned days=(1u<<DAYS)-1; int day=clock_valid()?today():-1;
            auto *v=cJSON_GetObjectItemCaseSensitive(j,"day");
            if(!day_filter(j,days)) day=-1;
            else if(v) day=int(v->valuedouble);
            if(!day_ok(day)) reply(j,false,"day: 0 (domingo) a 6 (sabado); sem hora valida, informe o dia");
            else if(!camera_ready || !usable(day)) reply(j,false,"Configure a camera e calibre o VAZIO desse compartimento antes do teste");
            else {
                int64_t now=mono(), start=now+int64_t(delay_s)*1000;
                cycle.cancel();
                bool ok=cycle.arm(now,start,start+int64_t(settings.window_s)*1000,settings);
                if(ok) cycle_day=day;
                demo=ok; resumed=false;
                reply(j,ok,ok?"Teste armado; depois dele a agenda diaria volta sozinha":"Falha ao armar teste"); status();
            }
        }
    }
    else if(!strcmp(op,"wifi")) {
        const char *ssid=text(j,"ssid"), *password=text(j,"password");
        esp_err_t e=!network_ready?ESP_ERR_INVALID_STATE:ssid?network_configure(ssid,password?password:""):ESP_ERR_INVALID_ARG;
        reply(j,e==ESP_OK,e==ESP_OK?"Wi-Fi salvo; conectando":e==ESP_ERR_INVALID_ARG?
            "ssid 1-32 caracteres; senha vazia ou 8-63 caracteres":"Falha ao salvar Wi-Fi");
    }
    else if(!strcmp(op,"telegram")) {
        const char *token=text(j,"token"), *chat=text(j,"chat_id");
        esp_err_t e=token && chat?notify_configure(token,chat):ESP_ERR_INVALID_ARG;
        reply(j,e==ESP_OK,e==ESP_OK?"Telegram salvo":e==ESP_ERR_INVALID_ARG?
            "token do BotFather e chat_id numerico (texto)":"Falha ao salvar Telegram");
    }
    else if(!strcmp(op,"test_notify")) {
        int64_t since=mono();
        bool photo=capture(0);
        static const char *TEST_TEXT="\U0001f9ea <b>Teste do Auditor de Medicação</b>\n"
            "✅ Notificações funcionando.\n\U0001f4f7 Foto atual da caixa em anexo.";
        bool ok=notify_configured() && (photo?send_photo(TEST_TEXT,since):notify_send(TEST_TEXT));
        reply(j,ok,ok?(network_connected()?"Teste enfileirado; acompanhe o evento notify":"Teste enfileirado; aguardando Wi-Fi"):
            "Configure o Telegram primeiro");
    }
    else reply(j,false,"Comando desconhecido");
    cJSON_Delete(j);
}
void serial_task(void *) {
    Command cmd{}; size_t n=0; bool overflow=false;
    while(true) {
        uint8_t ch;
        if(uart_read_bytes(UART_NUM_0,&ch,1,pdMS_TO_TICKS(100))!=1) continue;
        if(ch=='\r') continue;
        if(ch=='\n') {
            if(overflow) snprintf(cmd.text,sizeof(cmd.text),"{\"cmd\":\"line_too_long\"}");
            else cmd.text[n]='\0';
            if(n || overflow) xQueueSend(commands,&cmd,portMAX_DELAY);
            n=0; overflow=false;
        } else if(n<sizeof(cmd.text)-1 && !overflow) cmd.text[n++]=char(ch);
        else overflow=true;
    }
}
// Housekeeping that does not depend on the cycle: clock source, Wi-Fi, camera recovery.
void supervise() {
    int64_t now=mono();
    if(network_time_synced() && clock_source!=Clock::Sntp) {
        clock_source=Clock::Sntp; reschedule(); // a manual clock may have been off
        auto *j=event("clock"); cJSON_AddStringToObject(j,"source","sntp"); emit(j);
    }
    bool connected=network_connected();
    if(connected!=was_connected) {
        was_connected=connected;
        auto *j=event("wifi"); cJSON_AddBoolToObject(j,"connected",connected);
        cJSON_AddNumberToObject(j,"rssi",network_rssi()); emit(j);
    }
    // Retry a failed camera outside a window; a loose cable must not need a power cycle.
    if(!camera_ready && settings.profile && !cycle.sampling(now) && now-last_camera_retry>=60000) {
        last_camera_retry=now;
        camera_ready=camera_start(settings.profile)==ESP_OK;
        if(camera_ready) status();
    }
    // Tell the caregiver the device is back, once the schedule is known or after 2 min.
    if(!boot_notified && (cycle.state==State::Armed || now>120000)) { boot_notified=true; send_boot_notice(); }
}
} // namespace

extern "C" void app_main() {
    setvbuf(stdout,nullptr,_IONBF,0);
    // Never erase NVS automatically: schema/full-storage errors remain visible.
    storage_ready=nvs_flash_init()==ESP_OK;
    esp_err_t stored=storage_ready?load_settings(settings,calibrations):ESP_FAIL;
    if(stored!=ESP_OK) { settings=Settings{}; for(auto &c:calibrations) c=Calibration{}; }
    for(auto &f:frames) f=static_cast<uint8_t*>(heap_caps_malloc(W*H,MALLOC_CAP_SPIRAM));
    uart_config_t uart{};
    uart.baud_rate=115200; uart.data_bits=UART_DATA_8_BITS; uart.parity=UART_PARITY_DISABLE;
    uart.stop_bits=UART_STOP_BITS_1; uart.flow_ctrl=UART_HW_FLOWCTRL_DISABLE; uart.source_clk=UART_SCLK_DEFAULT;
    ESP_ERROR_CHECK(uart_param_config(UART_NUM_0,&uart));
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0,2048,0,0,nullptr,0));
    commands=xQueueCreate(8,sizeof(Command));
    if(!commands || xTaskCreate(serial_task,"usb_commands",4096,nullptr,4,nullptr)!=pdPASS) abort();
    // Camera first: its DMA buffers need contiguous internal RAM before Wi-Fi fragments the heap.
    camera_ready=camera_start(settings.profile)==ESP_OK;
    esp_err_t net=storage_ready?network_init():ESP_ERR_INVALID_STATE;
    network_ready=net==ESP_OK;
    esp_err_t notifier=notify_init();
    auto *boot=event("boot"); cJSON_AddStringToObject(boot,"version","3.0.0");
    cJSON_AddStringToObject(boot,"storage_load",esp_err_to_name(stored));
    cJSON_AddStringToObject(boot,"network",esp_err_to_name(net));
    cJSON_AddStringToObject(boot,"notify",esp_err_to_name(notifier));
    cJSON_AddStringToObject(boot,"reset_reason",reset_text());
    cJSON_AddNumberToObject(boot,"psram_bytes",esp_psram_is_initialized()?double(esp_psram_get_size()):0);
    cJSON_AddStringToObject(boot,"message","Autonomo: organizador semanal, hora por SNTP, agenda diaria e avisos pelo Telegram"); emit(boot); status();
    esp_task_wdt_add(nullptr); // a hung camera/driver call reboots the device (CONFIG_ESP_TASK_WDT_PANIC)
    int64_t heartbeat=mono();
    while(true) {
        esp_task_wdt_reset();
        supervise();
        schedule();
        State previous=cycle.state;
        // Sample only when still inside the window; tick() closes it otherwise.
        if(cycle.needs_sample(mono())) { Result r=observation(cycle_day); cycle.observe(mono(),r.label); }
        cycle.tick(mono()); report_transition(previous);
        Command cmd;
        if(xQueueReceive(commands,&cmd,pdMS_TO_TICKS(20))==pdTRUE) handle(cmd.text);
        answer_request();
        if(mono()-heartbeat>=10000) { status(); heartbeat=mono(); }
    }
}
