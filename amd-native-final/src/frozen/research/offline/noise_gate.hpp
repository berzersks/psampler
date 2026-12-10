#pragma once
#include "audio.hpp"
#include <cmath>
namespace offline {
// Estimate the noise floor only on stationary, spectrally broad frames. Broadband
// noise has low lag-one correlation and frequent zero crossings on this input.
class NoiseGate {
public:
    bool active(const Block& x) noexcept {
        double power=0,correlation=0;int crossings=0;
        for(std::size_t i=0;i<x.size();++i){
            const double v=x[i];power+=v*v;
            if(i){correlation+=v*x[i-1];crossings+=(x[i]>=0)!=(x[i-1]>=0);}
        }
        const double level=std::sqrt(power/x.size());
        peak_=std::max(level,peak_*.998);
        const bool broad=crossings>=54 && std::abs(correlation)<.32*power;
        if(level<floor_)floor_+=.35*(level-floor_);
        if(broad){
            ++broad_run_;
            if(broad_run_>=2) {
                if(!established_){floor_=level;established_=true;}
                else floor_+=.15*(level-floor_);
            }
        }else broad_run_=0;
        return level>=std::max({55.,.035*peak_,1.60*floor_});
    }
#ifdef AMD_HYBRID
    bool noisy() const noexcept {
        return established_ && floor_>=std::max(55.,.02*peak_);
    }
#endif
private:
    unsigned broad_run_=0;bool established_=false;
    double peak_=0,floor_=0;
};
}
