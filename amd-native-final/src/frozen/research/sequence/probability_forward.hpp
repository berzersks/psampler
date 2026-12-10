#pragma once
#include "../../experiments/segments/ctc_fusion.hpp"

// CTC forward in probability space. Rescale both rows of reachable path masses
// by one common factor per frame and store its logarithm. Within a frame all
// vocabulary paths therefore share a scale.
namespace joint {
template<std::size_t Nodes>
class ProbabilityForward {
    using Trie=ctc_kws::Trie<Nodes>;
    using Scores=std::array<ctc_kws::ForwardEvidence,ctc_kws::fusion_phrases>;
    struct Row {std::array<double,Nodes> blank,phone;};
    std::array<Row,2> rows_;
    std::size_t current_=0,consumed_=0;
    std::uint64_t origin_=0;
    double log_scale_=0,background_=0;
    float log_mass(std::size_t node)const noexcept{
        const auto& r=rows_[current_];return float(std::log(r.blank[node]+r.phone[node])+log_scale_);
    }
public:
    void reset() noexcept{origin_=0;consumed_=0;}
    std::size_t consumed(std::uint64_t origin,std::size_t n)const noexcept{
        return origin && origin_==origin && consumed_<=n?consumed_:0;
    }
    Scores forward(const Trie& trie,const std::array<float,ctc_kws::symbols>* input,
                   std::size_t n,std::uint64_t origin) noexcept{
        Scores scores;
        if(!n || n>400 || !input || trie.phrases()>scores.size())return scores;
        if(!consumed(origin,n)){
            current_=0;consumed_=0;origin_=origin;log_scale_=background_=0;
            std::fill_n(rows_[0].blank.begin(),trie.nodes(),0.);
            std::fill_n(rows_[0].phone.begin(),trie.nodes(),0.);rows_[0].blank[0]=1.;
        }
        for(std::size_t t=consumed_;t<n;++t){
            const auto& in=input[t];
            const auto high=*std::max_element(in.begin(),in.end());
            if(!std::isfinite(high)){reset();return {};}
            std::array<double,ctc_kws::symbols> emits;
            for(std::size_t i=0;i<emits.size();++i)emits[i]=std::exp(double(in[i])-high);
            auto& prev=rows_[current_];auto& next=rows_[1-current_];
            next.blank[0]=prev.blank[0]*emits[0];next.phone[0]=0;
            auto largest=next.blank[0];
            for(std::size_t i=1;i<trie.nodes();++i){
                const auto& node=trie.node(static_cast<std::uint16_t>(i));
                const auto parent=node.parent;
                const auto stay=prev.phone[i];
                next.blank[i]=(stay+prev.blank[i])*emits[0];
                const double extra=trie.node(parent).token==node.token?0.:prev.phone[parent];
                next.phone[i]=(stay+prev.blank[parent]+extra)*emits[node.token];
                largest=std::max(largest,std::max(next.blank[i],next.phone[i]));
            }
            if(!(largest>0)){reset();return {};}
            double inv=1./largest;
            for(std::size_t i=0;i<trie.nodes();++i){next.blank[i]*=inv;next.phone[i]*=inv;}
            log_scale_+=std::log(largest)+high;background_+=high;
            current_=1-current_;
        }
        consumed_=n;
        for(std::size_t j=0;j<trie.phrases();++j){
            const auto node=trie.phrase(static_cast<std::uint16_t>(j)).node;
            const auto count=trie.node(node).depth;
            auto& s=scores[j];s.log_mass=log_mass(node);s.phone_cost=-s.log_mass/count;
            s.relative_cost=(background_-s.log_mass)/count;s.unfinished_bound=s.phone_cost;
            auto parent=trie.node(node).parent;
            for(std::uint8_t left=1;left<=5 && parent; ++left){
                const auto bound=(-log_mass(parent)+1.4f*left)/count;
                if(bound<s.unfinished_bound){s.unfinished_bound=bound;s.remaining=left;}
                parent=trie.node(parent).parent;
            }
        }
        return scores;
    }
};
}
