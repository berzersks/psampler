#pragma once
#include "../../experiments/segments/ctc_fusion_stream_policy.hpp"
namespace joint {
struct SelectedTermGate {
    ctc_kws::FusionDecision operator()(const ctc_kws::FusionTemporalInput& in,
        const std::array<ctc_kws::ForwardEvidence,ctc_kws::fusion_phrases>& acoustic,
        std::size_t n,unsigned quiet,const ctc_kws::FusionProfile& policy) const noexcept {
        if(policy.weight!=1.){
            auto all=ctc_kws::temporal_phrases(in.templates,in.count,in.phrase_ids,in.frames,in.size);
            return ctc_kws::choose_fusion(all,acoustic,n,quiet,policy);
        }
        ctc_kws::TemplateEvidence temporal{};
        temporal.negative=1;
        auto result=ctc_kws::choose_fusion(temporal,acoustic,n,quiet,policy);
        if(!result.accepted)return result;
        namespace ref=tele::kws::refinement;
        ref::Shortlist<2> positives;ref::Shortlist<8> negatives;
        const auto coarse=tele::kws::detail::clip_shape(in.frames,in.size);
        for(std::size_t i=0;i<in.count;++i){
            const auto& t=in.templates[i].coarse;
            if(!t.length)continue;
            if(t.negative)ref::maybe_add(negatives,t,i,coarse,in.size);
            else if(in.phrase_ids[i]==result.phrase)ref::maybe_add(positives,t,i,coarse,in.size);
        }
        const auto fine=ref::resample(in.frames,in.size);
        const auto positive=ref::rerank(positives,in.templates,fine,in.size);
        const auto negative=ref::rerank(negatives,in.templates,fine,in.size);
        result.temporal_ratio=positive.score/std::max(1.e-7,double(negative.score));
        result.accepted=result.temporal_ratio<=policy.max_ratio;
        return result;
    }
};
}
