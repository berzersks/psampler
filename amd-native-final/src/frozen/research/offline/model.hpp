#pragma once
#include "../../experiments/normalization/bounded_front.hpp"
#include "../../experiments/segments/bounded_kws_refined.hpp"
#include "../../experiments/discriminative/bounded_context.hpp"
#include "audio.hpp"
#ifdef AMD_NOISE
#include "noise_gate.hpp"
#endif
#include <filesystem>
#include <iomanip>
#include <limits>
#include <vector>
#ifdef AMD_LEX
#include "lex.hpp"
#endif
#ifdef AMD_HYBRID
#include "../../experiments/normalization/phone_mlp.hpp"
#include "../../experiments/segments/bounded_hybrid.hpp"
#endif
#ifdef AMD_SEMANTIC
#include "semantic.hpp"
#endif
namespace offline {
namespace fs=std::filesystem;
enum Class : unsigned {Postal,Human,Menu,Unknown};
inline constexpr std::array<const char*,4> names={"caixa_postal","humano","ura","indeterminado"};
struct Policy {std::array<float,3> min{.5f,.5f,.5f}; float cue_ratio=1.f;};
struct Bank {
    tele_context::Model context;
    std::vector<std::string> texts;
    std::vector<tele::kws::RefinedTemplate> templates;
    Policy policy;
#ifdef AMD_SEMANTIC
    std::unique_ptr<SemanticBank> semantic;
    unsigned human_menu_wait_ms=0;
#endif
#ifdef AMD_LEX
    LexBank lex;
#endif
#ifdef AMD_HYBRID
    std::vector<tele::kws::RefinedTemplate> noisy_templates;
    std::vector<tele::kws::PhoneGraph> kws_graphs;
    tele::PhoneMlp kws_acoustic;
#ifdef AMD_COMPACT
    std::size_t longest_cue=0;
#endif
#endif
    void save(const fs::path& dir) const {
        fs::create_directories(dir);
#ifdef AMD_LEX
        lex.store(dir);
#endif
        std::ofstream meta(dir/"model.txt"), ref(dir/"templates.bin",std::ios::binary);
        meta<<"tele-offline-1\n"<<texts.size()<<' '<<templates.size()<<' '<<sizeof(tele::kws::RefinedTemplate)<<'\n';
        for(const auto& t:texts)meta<<std::quoted(t)<<'\n';
        context.save(meta);
        ref.write(reinterpret_cast<const char*>(templates.data()),templates.size()*sizeof(templates[0]));
#ifdef AMD_HYBRID
        meta<<"kws-noisy-v1 "<<noisy_templates.size()<<'\n';
        std::ofstream noisy(dir/"templates-noisy.bin",std::ios::binary);
        std::ofstream acoustic(dir/"kws-acoustic.txt");
        if(!noisy_templates.empty()) {
            noisy.write(reinterpret_cast<const char*>(noisy_templates.data()),
                        noisy_templates.size()*sizeof(noisy_templates[0]));
        }
        if(!kws_acoustic.save(acoustic))throw std::runtime_error("gravacao do modelo neural de KWS");
        noisy.close();acoustic.close();
        if(!noisy||!acoustic)throw std::runtime_error("gravacao do banco de KWS");
#endif
        meta.close();ref.close();if(!meta||!ref)throw std::runtime_error("falha ao gravar o modelo");
    }
    static Bank load(const fs::path& dir) {
        Bank b;std::ifstream meta(dir/"model.txt"), ref(dir/"templates.bin",std::ios::binary);
        std::string magic;std::size_t count=0,rows=0,width=0;
        if(!(meta>>magic>>count>>rows>>width)||magic!="tele-offline-1"||!count||count>1000||!rows||rows>10000||width!=sizeof(tele::kws::RefinedTemplate))
            throw std::runtime_error("modelo ausente ou incompativel em "+dir.string());
        for(std::size_t i=0;i<count;++i){std::string t;if(!(meta>>std::quoted(t)))throw std::runtime_error("dicionario truncado");b.texts.push_back(t);}
        b.context=tele_context::Model::load(meta);
        b.templates.resize(rows);read_exact(ref,b.templates.data(),rows*width);
        for(const auto& t:b.templates)
            if(t.coarse.phrase>=count||t.coarse.length>400)throw std::runtime_error("template invalido");
#ifdef AMD_HYBRID
        std::string kws_version;
        std::size_t noisy_rows=0;
        if(!(meta>>kws_version>>noisy_rows)||kws_version!="kws-noisy-v1"||noisy_rows>10000)
            throw std::runtime_error("banco hibrido ausente ou incompativel");
        std::ifstream noisy(dir/"templates-noisy.bin",std::ios::binary), acoustic(dir/"kws-acoustic.txt");
        if(!noisy||!b.kws_acoustic.load(acoustic))
            throw std::runtime_error("modelo neural de KWS ausente ou incompativel");
        if(noisy_rows) {
            b.noisy_templates.resize(noisy_rows);
            read_exact(noisy,b.noisy_templates.data(),noisy_rows*width);
        }
        for(const auto& t:b.noisy_templates)
            if(t.coarse.phrase>=count||t.coarse.length>400)throw std::runtime_error("template ruidoso invalido");
#ifdef AMD_COMPACT
        for(const auto& t:b.templates)if(!t.coarse.negative)
            b.longest_cue=std::max(b.longest_cue,std::size_t(t.coarse.length));
#endif
        b.kws_graphs.reserve(count);
        for(const auto& text:b.texts)b.kws_graphs.push_back(tele::kws::make_phone_graph(text));
#endif
        std::ifstream cuts(dir/"cuts.txt");
        if(!(cuts>>b.policy.min[0]>>b.policy.min[1]>>b.policy.min[2]>>b.policy.cue_ratio))
            throw std::runtime_error("limiares ausentes");
        for(float v:b.policy.min)if(!std::isfinite(v)||v<0||v>1.01f)throw std::runtime_error("limiar invalido");
        if(!std::isfinite(b.policy.cue_ratio)||b.policy.cue_ratio<0)throw std::runtime_error("limiar KWS invalido");
#ifdef AMD_LEX
        b.lex.restore(dir);
#endif
#ifdef AMD_SEMANTIC
        b.semantic=std::make_unique<SemanticBank>(SemanticBank::load(
            dir/"semantic-acoustic.txt",dir/"semantic-templates.txt",dir/"semantic-cuts.txt"));
        std::ifstream wait(dir/"fallback.txt");
        if(!(wait>>b.human_menu_wait_ms)||b.human_menu_wait_ms>10000)
            throw std::runtime_error("espera de contexto invalida");
#endif
        return b;
    }
};
inline double rms(const Block& b) noexcept {
    double sum=0;for(auto v:b)sum+=double(v)*v;return std::sqrt(sum/b.size());
}
struct Clip {std::vector<tele::Feature> frames;};
inline Clip training_clip(const std::string& path) {
    std::vector<tele::Feature> features;
    std::vector<double> energy;
    tele::Front front;
#ifdef AMD_NOISE
    NoiseGate gate;
    audio(path,"wav",[&](const Block& block){features.push_back(front.push(block.data()));energy.push_back(gate.active(block)?100.:0.);});
#else
    audio(path,"wav",[&](const Block& block){features.push_back(front.push(block.data()));energy.push_back(rms(block));});
#endif
    if(features.empty())return {};
    const double floor=std::max(55.,.035**std::max_element(energy.begin(),energy.end()));
    std::size_t a=0,z=energy.size();
    while(a<z&&energy[a]<floor)++a;
    while(z>a&&energy[z-1]<floor)--z;
    if(z-a<12)return {};
    if(z-a>400)a=z-400;
    return {{features.begin()+a,features.begin()+z}};
}
}
