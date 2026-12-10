#pragma once
#include "../offline/model.hpp"
#ifdef JOINT_SIMD_FRONT
#include "../../experiments/normalization/bounded_front_avx2.hpp"
#endif
#include "../../experiments/normalization/phone_ctc_v2.hpp"
#include "../../experiments/segments/ctc_fusion_stream.hpp"
#include "../../experiments/discriminative/open_practical.hpp"
#ifdef JOINT_FAST
#include "one_term_gate.hpp"
#ifdef JOINT_TEMPORAL_CACHE
#include "../phrase_context/cached_gate.hpp"
#endif
#include "probability_forward.hpp"
#endif

#ifdef JOINT_TEMPORAL_NET
#include "../temporal_net/policy.hpp"
#endif
#ifdef JOINT_SPLIT_INTENT
#include "../split_intent/assets.hpp"
#endif
#ifdef JOINT_WORD_CONSENSUS
#include "../word_ctc/live.hpp"
#endif
#ifdef JOINT_TRANSPOSED
#include "../../experiments/normalization/phone_ctc_v2_transposed.hpp"
#endif
#ifdef JOINT_ACTS
#include "../acts/live.hpp"
#endif
#if defined(JOINT_PACKED) || defined(JOINT_FORWARD_PACKED)
#include <optional>
#endif
#ifdef JOINT_PACKED
#include "../../experiments/normalization/ctc_keyword_packed.hpp"
#endif
#ifdef JOINT_CUE_CONTEXT
#include "../acts/cue_context.hpp"
#endif
#ifdef JOINT_FORWARD_PACKED
#include "../../experiments/normalization/probability_forward_packed.hpp"
#endif
namespace joint {
#ifdef JOINT_FAST
#if defined(JOINT_SPLIT_INTENT)
using StreamTermGate=lexical_composition::Gate;
#elif defined(JOINT_WORD_CONSENSUS)
using StreamTermGate=wordctc::Gate;
#elif defined(JOINT_TEMPORAL_CACHE)
using StreamTermGate=CachedTermGate;
#else
using StreamTermGate=SelectedTermGate;
#endif
#endif
#ifdef JOINT_TRANSPOSED
using PhoneEmitter=tele::PhoneCtcV2Transposed;
#else
using PhoneEmitter=tele::PhoneCtcV2;
#endif
struct Models {
#ifdef JOINT_TEMPORAL_NET
    std::optional<temporal_net::Policy> temporal;
#endif
#ifdef JOINT_WORD_CONSENSUS
    std::optional<wordctc::Policy> word_policy;
#endif
#ifdef JOINT_SPLIT_INTENT
    std::optional<split_intent::Assets> separate;
    std::optional<PhoneEmitter> intent_phones;
#endif
    offline::Bank templates;
    PhoneEmitter phones;
    ctc_kws::Trie<> trie;
    std::vector<std::uint16_t> clean_ids,noisy_ids;
    std::size_t longest=0;
#ifdef JOINT_FORWARD_PACKED
    std::optional<PackedProbabilityLayout<1536>> forward_layout;
#endif
    tele_open_context::Vocabulary vocabulary;
    tele_open_context::Model context;
    tele_open_context::PracticalPolicy intent_rules;
    ctc_kws::FusionProfile term_rules;
#if defined(JOINT_CUE_CONTEXT) && !defined(JOINT_CUE_TRACE)
    cue_context::Rule cue_rule;
#endif
#ifdef JOINT_PACKED
    std::optional<tele_ctc_keyword::PackedLayout> layout;
#endif
#if defined(JOINT_PACKED) || defined(JOINT_FORWARD_PACKED)
    Models(const Models&)=delete;
    Models& operator=(const Models&)=delete;
#endif
#ifdef JOINT_ACTS
    acts::Bank act_bank;
    acts::Head act_head;
    acts::Rules act_rules;
#endif

    Models(const std::filesystem::path& lab,int fold){
        const auto prefix="fold-"+std::to_string(fold);
        const auto reports=lab/"reports";
#if defined(JOINT_CUE_CONTEXT) && !defined(JOINT_CUE_TRACE)
        std::ifstream cue_file(reports/"cue-context"/(prefix+".txt"));
        cue_rule=cue_context::Rule::load(cue_file);
#endif
        templates=offline::Bank::load(reports/"offline-compact"/prefix/"model");
#ifdef JOINT_BUNDLE
        const auto bundle=reports/JOINT_BUNDLE/prefix;
        std::ifstream acoustic(bundle/"phones.txt"),words(bundle/"vocabulary.txt");
        std::ifstream model(bundle/"context.txt"),policy(bundle/"cuts.txt");
#else
        const auto cuts=lab/"experiments/discriminative/open-context-v2-runs";
        std::ifstream acoustic(reports/"offline-ctc-v2"/prefix/"model.txt");
        std::ifstream words(cuts/(prefix+"-vocabulary.txt")),model(cuts/(prefix+"-regression.txt"));
#ifdef JOINT_CONSERVATIVE
        std::ifstream policy(lab/"experiments/discriminative/open-hybrid-runs"/(prefix+"-hybrid-cuts.txt"));
#else
        std::ifstream policy(cuts/(prefix+"-practical-cuts.txt"));
#endif
#endif
        if(!phones.load(acoustic))throw std::runtime_error("emissor fonetico incompativel");
        vocabulary=tele_open_context::Vocabulary::load(words);
#ifdef JOINT_PACKED
        layout.emplace(vocabulary.graph(),[&](size_t i)->const std::vector<int>& {return vocabulary.phones(i);});
#endif
#ifdef JOINT_ACTS
        const auto act_dir=reports/"acoustic-acts"/prefix;
        std::ifstream bank_file(act_dir/"bank.txt"), head_file(act_dir/"head.txt"), act_policy(reports/"acts-per-class"/(prefix+".txt"));
        act_bank=acts::Bank::load(bank_file);
        act_head=acts::Head::load(head_file);
        act_rules=acts::Rules::load(act_policy);
#endif
        context=tele_open_context::Model::load(model);
        intent_rules=tele_open_context::PracticalPolicy::load(policy);
        std::ifstream term(reports/"offline-ctc-fusion"/prefix/"profile-ctc.txt");
        std::string kind;
        if(!(term>>kind>>term_rules.weight>>term_rules.max_ratio>>term_rules.min_margin>>term_rules.defer_debt) || (kind!="phone" && kind!="relative"))
            throw std::runtime_error("politica de expressao ausente");
        term_rules.relative=kind=="relative";
        std::vector<std::uint16_t> lookup(templates.texts.size(),ctc_kws::none);
        auto collect=[&](const auto& bank,auto& output){
            output.reserve(bank.size());
            for(const auto& item:bank){
                auto& ref=item.coarse;
                if(ref.negative || !ref.length){output.push_back(ctc_kws::none);continue;}
                auto& id=lookup.at(ref.phrase);
                if(id==ctc_kws::none){
                    const auto& text=templates.texts[ref.phrase];
                    const auto phones=tele::pronunciation(text,false);
                    id=trie.add(text,phones.data(),phones.size());
                }
                longest=std::max(longest,std::size_t(ref.length));output.push_back(id);
            }
        };
        collect(templates.templates,clean_ids);collect(templates.noisy_templates,noisy_ids);
#ifdef JOINT_FORWARD_PACKED
        forward_layout.emplace(trie);
#endif
#ifdef JOINT_WORD_CONSENSUS
        word_policy.emplace(reports/"word-ctc"/"concordancia"/prefix,vocabulary,trie);
#endif
#ifdef JOINT_SPLIT_INTENT
        const auto path=reports/"split-intent"/prefix;
        separate.emplace(path,trie);
        if(!separate->same_weights){
            std::ifstream in(path/"intent-phones.txt");
            if(!intent_phones.emplace().load(in))throw std::runtime_error("invalid intent acoustic model");
        }
#endif
#ifdef JOINT_TEMPORAL_NET
        temporal.emplace(reports/JOINT_TEMPORAL_NET/prefix);
#endif
        if(trie.phrases()!=60 || !longest)throw std::runtime_error("dicionario de expressoes incompativel");
    }
    ctc_kws::FusionBankView<> bank()const noexcept{
        return {trie,templates.templates.data(),templates.templates.size(),clean_ids.data(),
                templates.noisy_templates.data(),templates.noisy_templates.size(),noisy_ids.data(),longest};
    }
};
struct Decision {
    tele_open_context::PracticalDecision intent{};
    ctc_kws::FusionHit first{},last{};
};
class Stream {
public:
#if defined(JOINT_SPLIT_INTENT) || defined(JOINT_WORD_CONSENSUS)
    Stream(const Stream&)=delete;
    Stream& operator=(const Stream&)=delete;
#endif
    explicit Stream(const Models& m):m_(m),
#ifdef JOINT_TEMPORAL_NET
        temporal_(*m.temporal),
#endif
#ifdef JOINT_SPLIT_INTENT
        noise_feed_(m.separate->noise),
#endif
#ifdef JOINT_WORD_CONSENSUS
        word_stream_(*m.word_policy),
#endif
        terms_(m.bank(),m.term_rules
#ifdef JOINT_FORWARD_PACKED
#ifdef JOINT_SPLIT_INTENT
        ,StreamTermGate{m.bank().noisy_templates,noise_feed_.state(),m.separate->words,m.separate->duration,duration_work_,{m.separate->threshold,true}},PackedProbabilityForward<1536>(*m.forward_layout)
#elif defined(JOINT_WORD_CONSENSUS)
        ,StreamTermGate{word_stream_},PackedProbabilityForward<1536>(*m.forward_layout)
#else
        ,StreamTermGate{},PackedProbabilityForward<1536>(*m.forward_layout)
#endif
#endif
    ),intent_(m.vocabulary,m.context,m.intent_rules
#ifdef JOINT_ACTS
        ,m.act_bank,m.act_head,m.act_rules
#endif
#ifdef JOINT_PACKED
        ,*m.layout
#endif
    ){}
    bool push(const offline::Block& b) noexcept{
        auto feature=front_.push(b.data());auto probs=m_.phones.push(phone_state_,feature);
#ifdef JOINT_WORD_CONSENSUS
        word_stream_.observe(b,probs);
#endif
#ifdef JOINT_SPLIT_INTENT
        noise_feed_.push(b);
#endif
        const auto hit=terms_.push(b,feature,probs);
        const auto prior=intent_.decision().frame;
#ifdef JOINT_SPLIT_INTENT
        if(!prior){
            if(m_.intent_phones)intent_.push(m_.intent_phones->push(intent_phone_state_,feature));
            else intent_.push(probs);
        }
#else
        intent_.push(probs);
#endif
#ifdef JOINT_CUE_CONTEXT
        observation_=extra_.push(probs,hit,intent_.sustained_postal());
        if(!confirmed_.frame) {
            if(intent_.decision().frame) confirmed_=intent_.decision();
#ifndef JOINT_CUE_TRACE
            else if(m_.cue_rule.accepts(observation_,m_.intent_rules.minimum[0]))
                confirmed_={tele_context::Label::Postal,static_cast<std::uint32_t>(terms_.frames()),0,observation_.semantic,false};
#endif
            if(confirmed_.frame) return true;
        }
#endif
#ifdef JOINT_TEMPORAL_NET
        return temporal_.advance(feature,probs,terms_.frames(),intent_.decision(),terms_.first(),terms_.latest());
#else
        return bool(hit) || prior!=intent_.decision().frame;
#endif
    }
#if defined(JOINT_TEMPORAL_NET)
    Decision decision()const noexcept{return {temporal_.intent(),temporal_.first(),temporal_.latest()};}
#elif defined(JOINT_CUE_CONTEXT)
    Decision decision()const noexcept{return {confirmed_,terms_.first(),terms_.latest()};}
    const cue_context::Observation& cue_observation() const noexcept {return observation_;}
#else
    Decision decision()const noexcept{return {intent_.decision(),terms_.first(),terms_.latest()};}
#endif
private:
#ifdef JOINT_CUE_CONTEXT
    cue_context::Stream extra_;
    cue_context::Observation observation_{};
    tele_open_context::PracticalDecision confirmed_{};
#endif
    const Models& m_;
#ifdef JOINT_TEMPORAL_NET
    temporal_net::Decisions temporal_;
#endif
#ifdef JOINT_SIMD_FRONT
    tele::FrontAvx2 front_;
#else
    tele::Front front_;
#endif
    PhoneEmitter::State phone_state_;
#ifdef JOINT_SPLIT_INTENT
    PhoneEmitter::State intent_phone_state_{};
    lexical_composition::NoiseFeed noise_feed_;
    segmental_duration::Forward duration_work_;
#endif
#ifdef JOINT_WORD_CONSENSUS
    wordctc::Deferred word_stream_;
#endif
#ifdef JOINT_FORWARD_PACKED
    ctc_kws::PolicyFusionStream<1536,StreamTermGate,PackedProbabilityForward<1536>> terms_;
#elif defined(JOINT_FAST)
    ctc_kws::PolicyFusionStream<1536,StreamTermGate,ProbabilityForward<1536>> terms_;
#else
    ctc_kws::FusionStream<> terms_;
#endif
#ifdef JOINT_ACTS
    acts::LiveIntent intent_;
#elif defined(JOINT_PACKED)
    tele_open_context::PackedPracticalPredictor intent_;
#else
    tele_open_context::PracticalPredictor intent_;
#endif
};
}
