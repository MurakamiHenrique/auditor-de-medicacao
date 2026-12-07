#include "notify.hpp"
#include "events.hpp"
#include "network.hpp"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include <ctime>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
struct Item { char text[512]; uint8_t *jpeg; size_t len; };
struct Part { const void *data; size_t len; };
constexpr int ATTEMPTS=20;
constexpr char BOUNDARY[]="auditor7d3f9b2e";
QueueHandle_t queue=nullptr;
SemaphoreHandle_t lock=nullptr;
char token[64]{}, chat[24]{};
std::atomic<int> pending{0}, last_status{0};
std::atomic<int> request{int(Request::None)};
constexpr int POLL_MS=3000; // how often the bot looks for caregiver commands when idle

bool valid_token(const char *t) {
    const char *colon=strchr(t,':'); size_t n=strlen(t);
    if(!colon || colon==t || n>=sizeof(token) || n-(colon-t)<20) return false;
    // "<bot id digits>:<secret of letters, digits, _ or ->"
    for(const char *p=t;p<colon;++p) if(!isdigit((unsigned char)*p)) return false;
    for(const char *p=colon+1;*p;++p) if(!isalnum((unsigned char)*p) && *p!='_' && *p!='-') return false;
    return true;
}
bool valid_chat(const char *c) {
    size_t n=strlen(c), i=c[0]=='-';
    if(n<=i || n>=sizeof(chat)) return false;
    for(;i<n;++i) if(!isdigit((unsigned char)c[i])) return false;
    return true;
}
void report(int status, int attempt, bool photo, bool done) {
    auto *j=event("notify");
    cJSON_AddNumberToObject(j,"status",status); cJSON_AddNumberToObject(j,"attempt",attempt);
    cJSON_AddBoolToObject(j,"photo",photo); cJSON_AddBoolToObject(j,"delivered",status==200);
    cJSON_AddBoolToObject(j,"final",done); cJSON_AddNumberToObject(j,"pending",pending.load());
    emit(j);
}
// POST the parts as one body. Returns the HTTP status or -1 on transport failure.
int post(const char *tok, const char *method, const char *type, const Part *parts, int count) {
    char url[128]; snprintf(url,sizeof(url),"https://api.telegram.org/bot%s/%s",tok,method);
    esp_http_client_config_t cfg{};
    cfg.url=url; cfg.method=HTTP_METHOD_POST; cfg.timeout_ms=20000;
    cfg.crt_bundle_attach=esp_crt_bundle_attach;
    auto client=esp_http_client_init(&cfg);
    if(!client) return -1;
    esp_http_client_set_header(client,"Content-Type",type);
    size_t total=0; for(int i=0;i<count;++i) total+=parts[i].len;
    int status=-1;
    if(esp_http_client_open(client,int(total))==ESP_OK) {
        bool ok=true;
        for(int i=0;ok && i<count;++i) {
            auto *p=static_cast<const char*>(parts[i].data); size_t left=parts[i].len;
            while(ok && left) { int n=esp_http_client_write(client,p,int(left)); ok=n>0; if(ok) { p+=n; left-=size_t(n); } }
        }
        if(ok && esp_http_client_fetch_headers(client)>=0) {
            status=esp_http_client_get_status_code(client);
            char sink[64]; while(esp_http_client_read(client,sink,sizeof(sink))>0) {}
        }
    }
    esp_http_client_close(client); esp_http_client_cleanup(client);
    return status;
}
// ---- Caregiver commands: getUpdates on one kept-alive connection (no TLS handshake per poll).
struct Body { char *data; size_t len, cap; };
esp_err_t collect(esp_http_client_event_t *e) {
    auto *b=static_cast<Body*>(e->user_data);
    if(e->event_id==HTTP_EVENT_ON_DATA && b->len+e->data_len<b->cap) {
        memcpy(b->data+b->len,e->data,e->data_len); b->len+=e->data_len; b->data[b->len]='\0';
    }
    return ESP_OK;
}
esp_http_client_handle_t poller=nullptr;
long long next_update=0;
bool menu_ready=false;
// "/foto@MeuBot agora" -> "foto"; plain words without the slash are accepted too.
Request parse(const char *text) {
    char word[16]{}; size_t n=0;
    if(*text=='/') ++text;
    while(*text && *text!=' ' && *text!='@' && n<sizeof(word)-1) word[n++]=char(tolower((unsigned char)*text++));
    if(!strcmp(word,"foto")) return Request::Photo;
    if(!strcmp(word,"estado") || !strcmp(word,"status")) return Request::Status;
    if(!strcmp(word,"start") || !strcmp(word,"ajuda") || !strcmp(word,"help")) return Request::Help;
    return Request::None;
}
// Shows /foto and /estado in the chat's command menu; sent once per boot or reconfiguration.
void publish_menu(const char *tok) {
    static const char body[]=
        "{\"commands\":[{\"command\":\"foto\",\"description\":\"Foto do porta-comprimidos agora\"},"
        "{\"command\":\"estado\",\"description\":\"Proxima verificacao e ultimo resultado\"},"
        "{\"command\":\"ajuda\",\"description\":\"O que posso fazer\"}]}";
    Part part{body,sizeof(body)-1};
    menu_ready=post(tok,"setMyCommands","application/json",&part,1)==200;
}
// Reads at most one update. Messages from other chats are acknowledged and ignored; commands older
// than two minutes (sent while the device was off) are not answered.
void poll(const char *tok, const char *to) {
    static char data[4096];
    Body body{data,0,sizeof(data)}; data[0]='\0';
    char url[192];
    snprintf(url,sizeof(url),"https://api.telegram.org/bot%s/getUpdates?timeout=0&limit=1&offset=%lld&allowed_updates=%%5B%%22message%%22%%5D",
             tok,next_update);
    if(!poller) {
        esp_http_client_config_t cfg{};
        cfg.url=url; cfg.timeout_ms=10000; cfg.crt_bundle_attach=esp_crt_bundle_attach;
        cfg.keep_alive_enable=true; cfg.event_handler=collect; cfg.user_data=&body;
        poller=esp_http_client_init(&cfg);
        if(!poller) return;
    }
    esp_http_client_set_url(poller,url);
    esp_http_client_set_user_data(poller,&body);
    if(esp_http_client_perform(poller)!=ESP_OK || esp_http_client_get_status_code(poller)!=200) {
        esp_http_client_cleanup(poller); poller=nullptr; return; // reconnect on the next poll
    }
    auto *j=cJSON_Parse(data);
    auto *update=cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(j,"result"),0);
    auto *id=cJSON_GetObjectItemCaseSensitive(update,"update_id");
    if(cJSON_IsNumber(id)) {
        next_update=(long long)id->valuedouble+1;
        auto *message=cJSON_GetObjectItemCaseSensitive(update,"message");
        auto *from=cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(message,"chat"),"id");
        auto *text=cJSON_GetObjectItemCaseSensitive(message,"text");
        auto *date=cJSON_GetObjectItemCaseSensitive(message,"date");
        bool mine=cJSON_IsNumber(from) && (long long)from->valuedouble==strtoll(to,nullptr,10);
        bool fresh=!cJSON_IsNumber(date) || time(nullptr)<1704067200 || date->valuedouble>=double(time(nullptr)-120);
        Request r=mine && fresh && cJSON_IsString(text)?parse(text->valuestring):Request::None;
        if(r!=Request::None) {
            request=int(r);
            auto *e=event("telegram_command"); cJSON_AddStringToObject(e,"command",text->valuestring); emit(e);
        }
    }
    cJSON_Delete(j);
}
int deliver(const Item &item, const char *tok, const char *to) {
    if(!item.jpeg) {
        auto *j=cJSON_CreateObject();
        cJSON_AddStringToObject(j,"chat_id",to); cJSON_AddStringToObject(j,"text",item.text);
        cJSON_AddStringToObject(j,"parse_mode","HTML");
        char *body=cJSON_PrintUnformatted(j); cJSON_Delete(j);
        if(!body) return -1;
        Part part{body,strlen(body)};
        int status=post(tok,"sendMessage","application/json",&part,1);
        cJSON_free(body); return status;
    }
    static char head[1024];
    int n=snprintf(head,sizeof(head),
        "--%s\r\nContent-Disposition: form-data; name=\"chat_id\"\r\n\r\n%s\r\n"
        "--%s\r\nContent-Disposition: form-data; name=\"parse_mode\"\r\n\r\nHTML\r\n"
        "--%s\r\nContent-Disposition: form-data; name=\"caption\"\r\n\r\n%s\r\n"
        "--%s\r\nContent-Disposition: form-data; name=\"photo\"; filename=\"compartimento.jpg\"\r\n"
        "Content-Type: image/jpeg\r\n\r\n",BOUNDARY,to,BOUNDARY,BOUNDARY,item.text,BOUNDARY);
    if(n<0 || n>=int(sizeof(head))) return -1;
    char tail[32]; int t=snprintf(tail,sizeof(tail),"\r\n--%s--\r\n",BOUNDARY);
    char type[64]; snprintf(type,sizeof(type),"multipart/form-data; boundary=%s",BOUNDARY);
    Part parts[]={{head,size_t(n)},{item.jpeg,item.len},{tail,size_t(t)}};
    return post(tok,"sendPhoto",type,parts,3);
}
void task(void *) {
    Item item;
    while(true) {
        if(xQueueReceive(queue,&item,pdMS_TO_TICKS(POLL_MS))!=pdTRUE) {
            // Idle: look for caregiver commands.
            if(!network_connected()) continue;
            char tok[sizeof(token)], to[sizeof(chat)];
            xSemaphoreTake(lock,portMAX_DELAY); strcpy(tok,token); strcpy(to,chat); xSemaphoreGive(lock);
            if(!*tok || !*to) continue;
            if(!menu_ready) publish_menu(tok);
            poll(tok,to);
            continue;
        }
        for(int attempt=1;;++attempt) {
            // Wait for Wi-Fi without consuming attempts: an alert is still useful when late.
            while(!network_connected()) vTaskDelay(pdMS_TO_TICKS(2000));
            char tok[sizeof(token)], to[sizeof(chat)];
            xSemaphoreTake(lock,portMAX_DELAY); strcpy(tok,token); strcpy(to,chat); xSemaphoreGive(lock);
            int status=*tok && *to?deliver(item,tok,to):401;
            last_status=status;
            // 4xx other than rate limiting means wrong token/chat: retrying cannot help.
            bool done=status==200 || (status>=400 && status<500 && status!=429) || attempt>=ATTEMPTS;
            if(done) --pending;
            report(status,attempt,item.jpeg!=nullptr,done);
            if(done) break;
            vTaskDelay(pdMS_TO_TICKS(1000*std::min(300,5<<std::min(attempt,6))));
        }
        free(item.jpeg);
    }
}
}

esp_err_t notify_init() {
    lock=xSemaphoreCreateMutex();
    queue=xQueueCreate(8,sizeof(Item));
    if(!lock || !queue) return ESP_ERR_NO_MEM;
    nvs_handle_t h;
    if(nvs_open("telegram",NVS_READONLY,&h)==ESP_OK) {
        char tok[sizeof(token)]{}, to[sizeof(chat)]{}; size_t n=sizeof(tok), m=sizeof(to);
        if(nvs_get_str(h,"token",tok,&n)==ESP_OK && nvs_get_str(h,"chat",to,&m)==ESP_OK &&
           valid_token(tok) && valid_chat(to)) { strcpy(token,tok); strcpy(chat,to); }
        nvs_close(h);
    }
    // TLS handshakes need a large stack; lower priority than sampling.
    return xTaskCreate(task,"telegram",10240,nullptr,3,nullptr)==pdPASS?ESP_OK:ESP_ERR_NO_MEM;
}
esp_err_t notify_configure(const char *tok, const char *to) {
    if(!lock || !valid_token(tok) || !valid_chat(to)) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h; esp_err_t e=nvs_open("telegram",NVS_READWRITE,&h);
    if(e!=ESP_OK) return e;
    e=nvs_set_str(h,"token",tok);
    if(e==ESP_OK) e=nvs_set_str(h,"chat",to);
    if(e==ESP_OK) e=nvs_commit(h);
    nvs_close(h);
    if(e!=ESP_OK) return e;
    xSemaphoreTake(lock,portMAX_DELAY); strcpy(token,tok); strcpy(chat,to); menu_ready=false; next_update=0; xSemaphoreGive(lock);
    return ESP_OK;
}
bool notify_configured() {
    if(!lock) return false;
    xSemaphoreTake(lock,portMAX_DELAY); bool ok=*token && *chat; xSemaphoreGive(lock);
    return ok;
}
bool notify_send(const char *text, const uint8_t *jpeg, size_t jpeg_len) {
    if(!queue || !notify_configured()) return false;
    Item item{}; snprintf(item.text,sizeof(item.text),"%s",text);
    if(jpeg && jpeg_len) {
        // PSRAM first: queued photos must not take the internal RAM that TLS and Wi-Fi need.
        item.jpeg=static_cast<uint8_t*>(heap_caps_malloc_prefer(jpeg_len,2,MALLOC_CAP_SPIRAM,MALLOC_CAP_8BIT));
        if(item.jpeg) { memcpy(item.jpeg,jpeg,jpeg_len); item.len=jpeg_len; } // else text only
    }
    ++pending;
    if(xQueueSend(queue,&item,0)==pdTRUE) return true;
    --pending; free(item.jpeg); return false;
}
int notify_pending() { return pending; }
int notify_last_status() { return last_status; }
Request notify_take_request() { return Request(request.exchange(int(Request::None))); }
