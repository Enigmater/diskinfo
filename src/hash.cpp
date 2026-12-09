#include "hash.hpp"
#include <array>
#include <algorithm>

namespace {
uint32_t rotate(uint32_t n,unsigned bits) { return (n>>bits)|(n<<(32-bits)); }
}
std::string sha256(const Bytes& bytes) {
    // SHA-256 по FIPS 180-4; обрабатываем блоками, дополнительный буфер всего 128 байт.
    static constexpr uint32_t k[]={
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
    std::array<uint32_t,8> state={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    auto block=[&](const uint8_t* p) {
        std::array<uint32_t,64> w{};
        for(size_t i=0;i<16;++i) w[i]=(uint32_t(p[i*4])<<24)|(uint32_t(p[i*4+1])<<16)|(uint32_t(p[i*4+2])<<8)|p[i*4+3];
        for(size_t i=16;i<64;++i) {
            auto a=w[i-15],b=w[i-2]; w[i]=w[i-16]+(rotate(a,7)^rotate(a,18)^(a>>3))+w[i-7]+(rotate(b,17)^rotate(b,19)^(b>>10));
        }
        auto v=state;
        for(size_t i=0;i<64;++i) {
            uint32_t t1=v[7]+(rotate(v[4],6)^rotate(v[4],11)^rotate(v[4],25))+((v[4]&v[5])^(~v[4]&v[6]))+k[i]+w[i];
            uint32_t t2=(rotate(v[0],2)^rotate(v[0],13)^rotate(v[0],22))+((v[0]&v[1])^(v[0]&v[2])^(v[1]&v[2]));
            v={t1+t2,v[0],v[1],v[2],v[3]+t1,v[4],v[5],v[6]};
        }
        for(size_t i=0;i<8;++i) state[i]+=v[i];
    };
    size_t pos=0;
    while(bytes.size()-pos>=64) { block(bytes.data()+pos); pos+=64; }
    std::array<uint8_t,128> tail{}; size_t left=bytes.size()-pos;
    std::copy(bytes.begin()+static_cast<ptrdiff_t>(pos),bytes.end(),tail.begin()); tail[left]=0x80;
    size_t length=left<56?64:128; uint64_t bits=mul(bytes.size(),8);
    for(size_t i=0;i<8;++i) tail[length-1-i]=static_cast<uint8_t>(bits>>(i*8));
    block(tail.data()); if(length==128) block(tail.data()+64);
    std::string out; for(auto n:state) out+=hex(n,8);
    std::transform(out.begin(),out.end(),out.begin(),[](char c){return c>='A' && c<='F'?static_cast<char>(c-'A'+'a'):c;}); return out;
}
std::string sha256(const std::string& text) { return sha256(Bytes(text.begin(),text.end())); }
std::string base64(const Bytes& bytes) {
    static const char alphabet[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out; out.reserve((bytes.size()+2)/3*4);
    for(size_t p=0;p<bytes.size();p+=3) {
        uint32_t v=uint32_t(bytes[p])<<16;
        if(p+1<bytes.size()) v|=uint32_t(bytes[p+1])<<8;
        if(p+2<bytes.size()) v|=bytes[p+2];
        out+=alphabet[(v>>18)&63]; out+=alphabet[(v>>12)&63];
        out+=p+1<bytes.size()?alphabet[(v>>6)&63]:'='; out+=p+2<bytes.size()?alphabet[v&63]:'=';
    }
    return out;
}
Bytes unbase64(const std::string& text) {
    require(text.size()%4==0 && text.size()<=90*1024*1024,"Invalid/oversized Base64");
    const std::string alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"; Bytes out;
    for(size_t i=0;i<text.size();i+=4) {
        uint32_t value=0; unsigned padding=0;
        for(size_t j=0;j<4;++j) {
            char c=text[i+j];
            if(c=='=') { require(i+4==text.size() && j>=2,"Invalid Base64 padding"); ++padding; value<<=6; }
            else {
                require(!padding,"Non-final Base64 padding"); auto index=alphabet.find(c);
                require(index!=std::string::npos,"Invalid Base64 character"); value=(value<<6)|static_cast<uint32_t>(index);
            }
        }
        require(padding<=2,"Invalid Base64 padding"); out.push_back(static_cast<uint8_t>(value>>16));
        if(padding<2) out.push_back(static_cast<uint8_t>(value>>8));
        if(!padding) out.push_back(static_cast<uint8_t>(value));
    }
    require(base64(out)==text,"Non-canonical Base64"); return out;
}
