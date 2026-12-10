#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
extern "C" {
#include <bcg729/decoder.h>
}
#include <opus/opus.h>

namespace offline {
using Block=std::array<std::int16_t,160>;
inline unsigned le16(const unsigned char* p){return unsigned(p[0])|(unsigned(p[1])<<8);}
inline std::uint32_t le32(const unsigned char* p){return le16(p)|(std::uint32_t(le16(p+2))<<16);}
inline void read_exact(std::istream& in,void* dst,std::size_t n) {
    if (!in.read(static_cast<char*>(dst),n)) throw std::runtime_error("arquivo de audio truncado");
}
inline void skip_exact(std::istream& in,std::uint64_t n) {
    if(!n)return;in.ignore(static_cast<std::streamsize>(n));
    if(std::uint64_t(in.gcount())!=n)throw std::runtime_error("chunk WAV truncado");
}
inline std::int16_t g711(unsigned octet,bool alaw) {
    if (alaw) {
        const unsigned a=octet^0x55, seg=(a>>4)&7;
        int v=(a&15)*16+8;
        if(seg) v+=256;
        if(seg>1) v<<=seg-1;
        return a&128 ? v : -v;
    }
    const unsigned u=(~octet)&255;
    const int v=(((u&15)*8+132)<<((u>>4)&7))-132;
    return u&128 ? -v : v;
}

// File I/O, resampling and decoding are outside the streaming detector callback.
// Only complete, received 20-ms blocks are delivered. No artificial EOF silence.
template<class Callback>
std::uint64_t audio(const std::string& path,const std::string& encoding,Callback&& cb) {
    std::ifstream in(path,std::ios::binary);
    if(!in) throw std::runtime_error("nao foi possivel abrir o audio");
    Block block{}; unsigned used=0; std::uint64_t samples=0;
    auto emit=[&](std::int16_t x){ ++samples; block[used++]=x;
        if(used==block.size()) {cb(block);used=0;} };
    std::array<unsigned char,8192> buffer{};
    unsigned tag=1, channels=1, rate=8000, bits=16, alignment=2;
    std::uint64_t bytes=0;
    if(encoding=="wav") {
        read_exact(in,buffer.data(),12);
        if(std::memcmp(buffer.data(),"RIFF",4)||std::memcmp(buffer.data()+8,"WAVE",4))
            throw std::runtime_error("esperado WAV RIFF");
        const auto riff=le32(buffer.data()+4);
        if(riff<4) throw std::runtime_error("RIFF invalido");
        std::uint64_t remaining=riff-4; bool fmt=false;
        for(;;) {
            if(remaining<8) throw std::runtime_error("WAV sem dados");
            read_exact(in,buffer.data(),8);
            const auto n=le32(buffer.data()+4);
            const std::uint64_t padded=std::uint64_t(n)+(n%2);
            if(padded>remaining-8) throw std::runtime_error("tamanho de chunk WAV invalido");
            remaining-=8+padded;
            if(!std::memcmp(buffer.data(),"data",4)) {
                if(!fmt||!n) throw std::runtime_error("WAV sem formato/dados");
                bytes=n; break;
            }
            if(!std::memcmp(buffer.data(),"fmt ",4)) {
                if(n<16) throw std::runtime_error("fmt WAV curto");
                read_exact(in,buffer.data(),16);
                tag=le16(buffer.data()); channels=le16(buffer.data()+2);
                rate=le32(buffer.data()+4); alignment=le16(buffer.data()+12); bits=le16(buffer.data()+14);
                fmt=true; skip_exact(in,padded-16);
            } else skip_exact(in,padded);
            if(!in) throw std::runtime_error("WAV truncado");
        }
    } else {
        in.seekg(0,std::ios::end);const auto end=in.tellg();
        if(end<=0) throw std::runtime_error("audio vazio"); bytes=static_cast<std::uint64_t>(end);in.seekg(0);
        if(encoding=="pcma"||encoding=="pcmu"){tag=encoding=="pcma"?6:7;bits=8;alignment=1;}
        else if(encoding=="g729") tag=0x83;
        else if(encoding=="opus-packets") tag=0xffff;
        else throw std::runtime_error("formato de audio desconhecido");
    }
    if(tag==0x83) {
        if(channels!=1||rate!=8000||bytes%10) throw std::runtime_error("G.729 requer quadros de voz de 10 bytes");
        std::unique_ptr<bcg729DecoderChannelContextStruct,decltype(&closeBcg729DecoderChannel)> decoder(initBcg729DecoderChannel(),closeBcg729DecoderChannel);
        if(!decoder) throw std::runtime_error("decoder G.729");
        std::array<std::int16_t,80> frame{};
        for(;bytes;bytes-=10){read_exact(in,buffer.data(),10);bcg729Decoder(decoder.get(),buffer.data(),10,0,0,0,frame.data());for(auto x:frame)emit(x);}
    } else if(tag==0xffff && encoding=="opus-packets") {
        int code=0;
        std::unique_ptr<OpusDecoder,decltype(&opus_decoder_destroy)> decoder(opus_decoder_create(8000,1,&code),opus_decoder_destroy);
        if(code!=OPUS_OK||!decoder) throw std::runtime_error("decoder Opus");
        std::array<std::int16_t,960> frame{};
        while(bytes) {
            if(bytes<2) throw std::runtime_error("cabecalho Opus truncado");
            read_exact(in,buffer.data(),2);const unsigned n=(unsigned(buffer[0])<<8)|buffer[1];bytes-=2;
            if(!n||n>1275||n>bytes)throw std::runtime_error("tamanho de pacote Opus invalido");
            read_exact(in,buffer.data(),n);bytes-=n;
            const int out=opus_decode(decoder.get(),buffer.data(),n,frame.data(),frame.size(),0);
            if(out<=0)throw std::runtime_error("pacote Opus invalido");
            for(int i=0;i<out;++i)emit(frame[i]);
        }
    } else {
        if(!((tag==1&&bits==16)||((tag==6||tag==7)&&bits==8)) || channels<1||channels>2 ||
           rate<8000 || rate>96000 || alignment!=channels*(bits/8) || bytes%alignment)
            throw std::runtime_error("WAV requer PCM16 ou G.711, 1-2 canais, 8 a 96 kHz");
        std::int64_t sum=0; unsigned count=0,phase=0;
        while(bytes) {
            // Do not wait for a large file buffer on a live WAV pipe.
            const auto quantum=std::min<std::size_t>(buffer.size()/alignment,(rate+49)/50)*alignment;
            auto n=std::min<std::uint64_t>(quantum,bytes);
            read_exact(in,buffer.data(),n);bytes-=n;
            for(std::size_t i=0;i<n;i+=alignment) {
                int sample=0;
                for(unsigned c=0;c<channels;++c) {
                    const auto* p=buffer.data()+i+c*(bits/8);
                    sample+=tag==1?static_cast<std::int16_t>(le16(p)):g711(*p,tag==6);
                }
                sum+=sample/static_cast<int>(channels);++count;phase+=8000;
                if(phase>=rate){phase-=rate;emit(static_cast<std::int16_t>(sum/count));sum=0;count=0;}
            }
        }
    }
    return samples;
}
}
