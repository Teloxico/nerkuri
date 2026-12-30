#pragma once

#include "../utils/scrolling_buffer.h"
#include <algorithm>
#include <cmath>

// Times are elapsed seconds in the GUI session. Callers use one reference
// time across all lanes, never independently round the other lanes.
namespace timeline {
inline int index(const ScrollingBuffer& s, int n) { return (s.Offset+n)%s.Size(); }
inline float time(const ScrollingBuffer& s,int n) { return s.DataX[index(s,n)]; }
inline float value(const ScrollingBuffer& s,int n) { return s.DataY[index(s,n)]; }
inline int lowerBound(const ScrollingBuffer& s,float t) {
    int a=0,b=s.Size();
    while (a<b) {
        const int mid=a+(b-a)/2;
        if(time(s,mid)<t) a=mid+1;
        else b=mid;
    }
    return a;
}

struct Summary {
    float mean = -1, peak = -1, peakTime = -1;
};

// Arithmetic sample mean. Unknown and warm-up readings are missing, not
// zero. Keep the most recent occurrence of a repeated maximum for pinning.
inline Summary summarize(const ScrollingBuffer& s, float since) {
    double sum=0;
    int count=0;
    Summary result;
    for (int i=lowerBound(s,since);i<s.Size();++i) {
        const float v=value(s,i);
        if (!(v>=0) || !std::isfinite(v)) continue;
        sum+=v;
        ++count;
        if (v>=result.peak) {
            result.peak=v;
            result.peakTime=time(s,i);
        }
    }
    if (count) result.mean=static_cast<float>(sum/count);
    return result;
}

inline float read(const ScrollingBuffer& s,float t) {
    const int n=lowerBound(s,t);
    return n<s.Size() && time(s,n)==t ? value(s,n) : -1.f;
}

inline float pick(const ScrollingBuffer& s,const ScrollingBuffer& gaps,float t,float pixel) {
    if(s.Empty() || pixel<=0) return -1;
    const int n=lowerBound(s,t);
    if((n==0 && time(s,0)-t>pixel*.5f) || (n==s.Size() && t-s.LatestX()>pixel*.5f)) return -1;
    if(n>0 && n<s.Size() && time(s,n)-t>pixel*.5f && t-time(s,n-1)>pixel*.5f &&
       read(gaps,time(s,n))>=0) return -1;
    int best=n==s.Size() || (n>0 && t-time(s,n-1)<time(s,n)-t) ? n-1 : n;
    // When samples share a pixel, preserve access to brief bursts.
    for(int i=lowerBound(s,t-pixel*.5f);i<s.Size() && time(s,i)<=t+pixel*.5f;++i)
        if(!std::isfinite(value(s,best)) || value(s,i)>value(s,best)) best=i;
    return time(s,best);
}
} // namespace timeline
