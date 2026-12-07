#include "auditor.hpp"
#include <algorithm>
#include <cmath>

namespace auditor {
const char *name(Observation v) {
    switch(v) { case Observation::Present: return "present"; case Observation::Empty: return "empty"; default: return "unknown"; }
}
const char *name(State v) {
    switch(v) { case State::Idle:return "idle"; case State::Armed:return "armed";
        case State::Monitoring:return "monitoring"; case State::Removed:return "removed";
        case State::NotLoaded:return "not_loaded"; case State::Alert:return "alert";
        case State::LateRemoved:return "late_removed"; default:return "fault"; }
}
bool notifiable(State v) {
    return v==State::Removed || v==State::NotLoaded || v==State::Alert || v==State::LateRemoved || v==State::Fault;
}
int64_t next_window_offset(int64_t now_s, const Settings &s) {
    int64_t start=s.hour*3600+s.minute*60;
    int64_t d=((start-now_s)%DAY_S+DAY_S)%DAY_S;
    if(d && DAY_S-d<s.window_s) return d-DAY_S; // Today's window is still open.
    return d;
}
bool next_check(int64_t now_s, int weekday, unsigned days, bool resume, const Settings &s, int64_t &offset, int &day) {
    if(!(days&((1u<<DAYS)-1)) || weekday<0 || weekday>=DAYS) return false;
    int64_t o=next_window_offset(now_s,s);
    if(o<0 && !resume) o+=DAY_S;
    // Day of the window start; a window open since yesterday evening belongs to yesterday.
    int64_t start=now_s+o, shift=start>=0?start/DAY_S:-1;
    for(int k=0;k<DAYS;++k) {
        int d=int(((weekday+shift+k)%DAYS+DAYS)%DAYS);
        if(days&(1u<<d)) { offset=o+int64_t(k)*DAY_S; day=d; return true; }
    }
    return false;
}
bool configured(const Roi &r) { return r.w>0 || r.h>0 || r.x || r.y; }
bool same_roi(const Roi &a, const Roi &b) { return a.x==b.x && a.y==b.y && a.w==b.w && a.h==b.h; }
namespace {
// Small compartments are fine: a cell may then be a single pixel.
bool valid(const Roi &r) {
    return !configured(r) || (r.x>=0 && r.y>=0 && r.w>=16 && r.h>=16 && r.w<=W && r.h<=H &&
        r.x<=W-r.w && r.y<=H-r.h && r.w*r.h<=W*H*3/4);
}
} // namespace
bool valid(const Settings &s) {
    for(const auto &r:s.rois) if(!valid(r)) return false;
    return s.hour>=0 && s.hour<24 && s.minute>=0 && s.minute<60 &&
        s.interval_s>=1 && s.interval_s<=3600 && s.confirmations>=2 && s.confirmations<=10 &&
        s.window_s>=s.interval_s*s.confirmations && s.window_s<=43200 &&
        s.late_s>=0 && s.late_s<=43200 && s.window_s+s.late_s<=DAY_S-3600 &&
        std::isfinite(s.change) && s.change>=5 && s.change<=120 && s.min_cells>=1 && s.min_cells<=N/2 &&
        std::isfinite(s.margin) && s.margin>=1 && s.margin<=40 &&
        std::isfinite(s.context_distance) && s.context_distance>=1 && s.context_distance<=80 &&
        std::isfinite(s.stability) && s.stability>=1 && s.stability<=40 && s.profile>=0 && s.profile<=2 &&
        s.days>=0 && s.days<(1<<DAYS);
}
float distance(const uint8_t *a, const uint8_t *b, size_t n) {
    if (!n) return 255;
    uint32_t sum=0;
    for(size_t i=0;i<n;++i) sum+=std::abs(int(a[i])-int(b[i]));
    return float(sum)/float(n);
}
namespace {
// Median of the signed differences v-ref: the brightness shift of the whole ROI. A dose covers
// less than half of the ROI, so it does not move the median.
int median_offset(const Feature &v, const Feature &ref) {
    uint16_t histogram[511]{};
    for(int i=0;i<N;++i) ++histogram[int(v[i])-int(ref[i])+255];
    int seen=0;
    for(int d=0;d<511;++d) if((seen+=histogram[d])>=N/2) return d-255;
    return 0;
}
void corrected(const Feature &v, const Feature &ref, int offset, uint8_t *out, uint16_t *histogram) {
    for(int i=0;i<N;++i) {
        int d=std::min(255,std::abs(int(v[i])-int(ref[i])-offset));
        out[i]=uint8_t(d); ++histogram[d];
    }
}
} // namespace
Change compare(const Feature &v, const Feature &ref, float threshold) {
    Change c; c.offset=float(median_offset(v,ref));
    uint8_t diff[N]; uint16_t histogram[256]{};
    corrected(v,ref,int(c.offset),diff,histogram);
    constexpr int K=N/10;
    int taken=0; uint32_t sum=0;
    for(int d=255;d>=0 && taken<K;--d) {
        int n=std::min(int(histogram[d]),K-taken);
        sum+=uint32_t(n*d); taken+=n;
    }
    c.top=float(sum)/K;
    for(int i=0;i<N;++i) c.cells+=diff[i]>threshold;
    // Strong cells, eroded by a 4-neighbour cross: a dose is solid, an edge displaced by a pixel or
    // two is a line at most two cells wide and disappears. Cells outside the ROI count as weak.
    bool strong[N], core[N];
    for(int i=0;i<N;++i) strong[i]=diff[i]>2*threshold;
    for(int i=0;i<N;++i) {
        int x=i%SIDE, y=i/SIDE;
        core[i]=strong[i] && x>0 && x<SIDE-1 && y>0 && y<SIDE-1 &&
            strong[i-1] && strong[i+1] && strong[i-SIDE] && strong[i+SIDE];
    }
    // Largest 4-connected group of core cells (flood fill with an explicit queue).
    bool seen[N]{}; uint16_t queue[N];
    for(int start=0;start<N;++start) {
        if(seen[start] || !core[start]) continue;
        int head=0, tail=0; queue[tail++]=uint16_t(start); seen[start]=true;
        while(head<tail) {
            int i=queue[head++], x=i%SIDE, y=i/SIDE;
            int next[4]={x>0?i-1:-1, x<SIDE-1?i+1:-1, y>0?i-SIDE:-1, y<SIDE-1?i+SIDE:-1};
            for(int j:next) if(j>=0 && !seen[j] && core[j]) { seen[j]=true; queue[tail++]=uint16_t(j); }
        }
        c.blob=std::max(c.blob,tail);
    }
    return c;
}
float noise_level(const Feature &v, const Feature &ref) {
    uint8_t diff[N]; uint16_t histogram[256]{};
    corrected(v,ref,median_offset(v,ref),diff,histogram);
    int above=0;
    for(int d=255;d>=0;--d) if((above+=histogram[d])>=N/100) return float(d);
    return 0;
}
float cell_threshold(const Calibration &c, const Settings &s) { return std::max(s.change,c.noise+s.margin); }
float context_distance(const Sample &a, const Sample &b) {
    if(a.context_count<32 || a.context_count>GUARD || a.context_count!=b.context_count) return 255;
    return distance(a.context.data(),b.context.data(),a.context_count);
}
bool extract(const uint8_t *gray, size_t len, const Settings &s, int day, Sample &out) {
    if(!gray || len!=W*H || day<0 || day>=DAYS || !valid(s) || !configured(s.rois[day])) return false;
    const Roi &r=s.rois[day];
    unsigned dark=0, bright=0;
    for(int j=0;j<SIDE;++j) for(int i=0;i<SIDE;++i) {
        int x0=r.x+i*r.w/SIDE, x1=std::max(x0+1,r.x+(i+1)*r.w/SIDE);
        int y0=r.y+j*r.h/SIDE, y1=std::max(y0+1,r.y+(j+1)*r.h/SIDE);
        unsigned sum=0, count=0;
        for(int y=y0;y<y1;++y) for(int x=x0;x<x1;++x) { sum+=gray[y*W+x]; ++count; }
        auto v=uint8_t(sum/count); out.roi[j*SIDE+i]=v;
        dark+=v<8; bright+=v>247;
    }
    // Pack only points outside every compartment: a large crop must not dilute scene changes.
    int k=0;
    out.context.fill(0);
    for(int y=10;y<H;y+=20) for(int x=10;x<W;x+=20) {
        bool in=false;
        for(const auto &c:s.rois) in=in || (configured(c) && x>=c.x-4 && x<c.x+c.w+4 && y>=c.y-4 && y<c.y+c.h+4);
        if(in) continue;
        // 9x9 mean: single pixels carry JPEG block noise of several grey levels.
        unsigned sum=0, count=0;
        for(int yy=y-4;yy<=y+4;++yy) for(int xx=x-4;xx<=x+4;++xx)
            if(yy>=0 && yy<H && xx>=0 && xx<W) { sum+=gray[yy*W+xx]; ++count; }
        out.context[k++]=uint8_t(sum/count);
    }
    out.context_count=uint16_t(k);
    out.quality=dark<N*0.7f && bright<N*0.7f && k>=32;
    return true;
}
bool calibrated(const Calibration &c, const Settings &s) {
    return valid(s) && c.has_empty && c.empty.quality && std::isfinite(c.noise) && c.noise>=0 && c.noise<=255;
}
Result classify(const Sample &v, const Calibration &c, const Settings &s) {
    Result r;
    if(!v.quality || !calibrated(c,s)) return r;
    r.threshold=cell_threshold(c,s);
    r.change=compare(v.roi,c.empty.roi,r.threshold);
    r.context=context_distance(v,c.empty);
    // Scene moved or light changed: the reference no longer describes an empty compartment.
    if(r.context>s.context_distance || std::abs(r.change.offset)>s.context_distance) return r;
    if(r.change.blob>=s.min_cells) r.label=Observation::Present;
    else if(r.change.blob<=s.min_cells/2) r.label=Observation::Empty;
    return r;
}
bool Cycle::arm(int64_t now, int64_t start, int64_t end, const Settings &s) {
    if(state==State::Armed || sampling(now) || !valid(s) || start<now || end<=start) return false;
    settings_=s; start_=start; end_=end; late_end_=end; next_=start;
    last_=-1; streak_=0; seen_present_=false; latest_=Observation::Unknown; state=State::Armed;
    return true;
}
void Cycle::cancel() { state=State::Idle; streak_=0; last_=-1; seen_present_=false; }
bool Cycle::needs_sample(int64_t now) const {
    if(state==State::Armed || state==State::Monitoring) return now>=next_ && now<=end_;
    return state==State::Alert && now>=next_ && now<=late_end_;
}
void Cycle::record(int64_t now, Observation value) {
    if(last_>=0 && now-last_>int64_t(settings_.interval_s)*1000+2000) streak_=0;
    last_=now; latest_=value;
    // Schedule from completion: no rapid catch-up frames after a slow camera.
    next_=now+int64_t(settings_.interval_s)*1000;
    streak_=value==Observation::Empty?streak_+1:0;
}
void Cycle::observe(int64_t now, Observation value) {
    if(now<start_) return;
    if(state==State::Armed) state=State::Monitoring;
    if(state==State::Monitoring) {
        if(now>end_) { tick(now); return; } // Never credit late captures.
        record(now,value);
        if(value==Observation::Present) seen_present_=true;
        // Persistent empty without any presence in the window: the dose was never seen.
        if(streak_>=settings_.confirmations) state=seen_present_?State::Removed:State::NotLoaded;
    } else if(state==State::Alert && now<=late_end_) {
        record(now,value);
        if(streak_>=settings_.confirmations) state=State::LateRemoved;
    }
}
void Cycle::tick(int64_t now) {
    if(state==State::Armed && now>=start_) state=State::Monitoring;
    if(state==State::Monitoring && now>=end_) {
        bool fresh=last_>=start_ && now-last_<=int64_t(settings_.interval_s)*1000+2000;
        if(fresh && latest_==Observation::Present) {
            state=State::Alert; streak_=0; late_end_=end_+int64_t(settings_.late_s)*1000;
        } else state=State::Fault;
    }
}
} // namespace auditor
