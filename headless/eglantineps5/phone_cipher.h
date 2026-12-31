// SPDX-License-Identifier: GPL-3.0-or-later
// What a phone sends this console, so that who listens on the home network learns nothing and nobody else can send
// anything (phone_file.h).
//
// The key is made anew each time and stands only in the code the phone scans, after the address's '#': a browser never
// sends that part. (The browser's own functions for this are only there for https pages, so the phone's page has its own.)
// It does not help against someone who can change what the network carries: they could change the page itself.
//
// A few words (kScript, Open): two keys are made of the key, one for the text and one for its seal. The text is mixed with
// HMAC-SHA256 of a number used once and a counter; the seal is HMAC-SHA256 of that number and the mixed text, and is looked
// at first. Sent: <number: 32 hex><seal: 64 hex><mixed text: hex>.
//
// A file (kPartScript, Parts), in parts: keys of its own for each time it is sent; a part is mixed with ChaCha20 (RFC 8439,
// the part's number in the nonce) and followed by the HMAC-SHA256 of its number and what was mixed. So a part cannot be
// changed, repeated, left out or put elsewhere.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include "../hmac_sha256.h"

namespace Eden::PhoneCipher {
inline constexpr std::size_t kNumber = 32, kSeal = 64;
inline constexpr std::size_t Sent(std::size_t text) { return kNumber + kSeal + 2 * text; }

// False: not from who has the key, or changed on the way.
inline bool Open(std::string_view key, std::string_view sent, std::string* text) {
    text->clear();
    if (key.empty() || sent.size() < kNumber + kSeal || sent.size() % 2 != 0) return false;
    if (sent.find_first_not_of("0123456789abcdef") != std::string_view::npos) return false;
    const std::string number(sent.substr(0, kNumber));
    const std::string_view seal = sent.substr(kNumber, kSeal), mixed = sent.substr(kNumber + kSeal);
    const std::string real = ArtServer::HmacSha256(ArtServer::HmacSha256(key, "seal"), number + std::string(mixed));
    unsigned char differs = 0;
    for (std::size_t i = 0; i < kSeal; ++i) differs |= static_cast<unsigned char>(real[i] ^ seal[i]);
    if (differs != 0) return false;
    const std::string own = ArtServer::HmacSha256(key, "text");
    const auto value = [](std::string_view hex, std::size_t at) {
        const auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
        return digit(hex[at]) * 16 + digit(hex[at + 1]);
    };
    std::string block;
    for (std::size_t i = 0; i < mixed.size() / 2; ++i) {
        if (i % 32 == 0) block = ArtServer::HmacSha256(own, number + ":" + std::to_string(i / 32));
        text->push_back(static_cast<char>(value(mixed, 2 * i) ^ value(block, 2 * (i % 32))));
    }
    return true;
}

// The same for the phone's page: seal(key, text) gives what is sent.
inline constexpr const char* kScript = R"(
const K=[],H=[];
for(let n=2;K.length<64;n++){let p=true;for(let i=2;i*i<=n;i++)if(n%i===0){p=false;break;}
 if(p){const f=x=>(x-Math.floor(x))*4294967296|0;if(H.length<8)H.push(f(Math.sqrt(n)));K.push(f(Math.cbrt(n)));}}
const hex=b=>Array.from(b,x=>x.toString(16).padStart(2,'0')).join('');
const sha=b=>{const h=H.slice(),l=b.length,m=new Uint8Array(((l+8>>6)+1)<<6),v=new DataView(m.buffer),w=new Int32Array(64);
 m.set(b);m[l]=128;v.setUint32(m.length-4,l*8);
 const r=(x,n)=>x>>>n|x<<32-n;
 for(let o=0;o<m.length;o+=64){
  for(let i=0;i<64;i++)w[i]=i<16?v.getInt32(o+4*i):(r(w[i-2],17)^r(w[i-2],19)^w[i-2]>>>10)+w[i-7]+(r(w[i-15],7)^r(w[i-15],18)^w[i-15]>>>3)+w[i-16]|0;
  let [a,q,c,d,e,f,g,s]=h;
  for(let i=0;i<64;i++){const t=s+(r(e,6)^r(e,11)^r(e,25))+(e&f^~e&g)+K[i]+w[i]|0,u=(r(a,2)^r(a,13)^r(a,22))+(a&q^a&c^q&c)|0;
   s=g;g=f;f=e;e=d+t|0;d=c;c=q;q=a;a=t+u|0;}
  [a,q,c,d,e,f,g,s].forEach((x,i)=>{h[i]=h[i]+x|0;});}
 const out=new Uint8Array(32),z=new DataView(out.buffer);h.forEach((x,i)=>z.setInt32(4*i,x));return out;};
const bytes=t=>new TextEncoder().encode(t);
const hmac=(k,t)=>{const p=new Uint8Array(64),m=bytes(t);p.set(bytes(k));
 const a=new Uint8Array(64+m.length);a.set(p.map(x=>x^54));a.set(m,64);
 const b=new Uint8Array(96);b.set(p.map(x=>x^92));b.set(sha(a),64);return sha(b);};
const seal=(key,text)=>{const n=hex(crypto.getRandomValues(new Uint8Array(16))),own=hex(hmac(key,'text')),b=bytes(text);
 let k;const c=hex(b.map((x,i)=>{if(i%32===0)k=hmac(own,n+':'+i/32);return x^k[i%32];}));
 return n+hex(hmac(hex(hmac(key,'seal')),n+c))+c;};
)";

// ---- a file, in parts ----
inline constexpr std::size_t kPartSeal = 32;

class Parts {
public:
    // id: the number the phone chose for this time.
    Parts(std::string_view key, const std::string& id) {
        const std::string own = ArtServer::HmacSha256(key, "file:" + id);
        Raw(ArtServer::HmacSha256(own, "mix"), mix_);
        unsigned char seal[64]{};
        Raw(ArtServer::HmacSha256(own, "seal"), seal);
        for (std::size_t i = 0; i < 64; ++i) {
            inner_[i] = seal[i] ^ 54;
            outer_[i] = seal[i] ^ 92;
        }
    }
    // sent: the part and its seal; the part itself takes its place. False: not from who has the key, or changed.
    bool Open(std::uint32_t number, std::string* sent) const {
        if (sent->size() < kPartSeal) return false;
        const std::size_t size = sent->size() - kPartSeal;
        unsigned char* data = reinterpret_cast<unsigned char*>(sent->data());
        const unsigned char at[8] = {static_cast<unsigned char>(number), static_cast<unsigned char>(number >> 8),
                                     static_cast<unsigned char>(number >> 16), static_cast<unsigned char>(number >> 24)};
        unsigned char digest[32];
        self_update_sha256 hash;
        self_update_sha256_start(&hash);
        self_update_sha256_add(&hash, inner_, 64);
        self_update_sha256_add(&hash, at, 8);
        self_update_sha256_add(&hash, data, size);
        self_update_sha256_finish(&hash, digest);
        self_update_sha256_start(&hash);
        self_update_sha256_add(&hash, outer_, 64);
        self_update_sha256_add(&hash, digest, 32);
        self_update_sha256_finish(&hash, digest);
        unsigned char differs = 0;
        for (std::size_t i = 0; i < kPartSeal; ++i) differs |= static_cast<unsigned char>(digest[i] ^ data[size + i]);
        if (differs != 0) return false;
        Mix(number, data, size);
        sent->resize(size);
        return true;
    }

private:
    static void Raw(const std::string& hex, unsigned char* out) {
        const auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
        for (std::size_t i = 0; i < 32; ++i) out[i] = static_cast<unsigned char>(digit(hex[2 * i]) * 16 + digit(hex[2 * i + 1]));
    }
    void Mix(std::uint32_t number, unsigned char* data, std::size_t size) const {
        std::uint32_t start[16] = {1634760805u, 857760878u, 2036477234u, 1797285236u};
        std::memcpy(start + 4, mix_, 32); // (little-endian, as the console)
        start[13] = number;
        for (std::size_t from = 0; from < size; from += 64, ++start[12]) {
            std::uint32_t x[16];
            std::memcpy(x, start, sizeof(x));
            const auto turn = [](std::uint32_t v, int by) { return v << by | v >> (32 - by); };
            const auto quarter = [&](int a, int b, int c, int d) {
                x[a] += x[b], x[d] = turn(x[d] ^ x[a], 16);
                x[c] += x[d], x[b] = turn(x[b] ^ x[c], 12);
                x[a] += x[b], x[d] = turn(x[d] ^ x[a], 8);
                x[c] += x[d], x[b] = turn(x[b] ^ x[c], 7);
            };
            for (int i = 0; i < 10; ++i) {
                quarter(0, 4, 8, 12), quarter(1, 5, 9, 13), quarter(2, 6, 10, 14), quarter(3, 7, 11, 15);
                quarter(0, 5, 10, 15), quarter(1, 6, 11, 12), quarter(2, 7, 8, 13), quarter(3, 4, 9, 14);
            }
            for (int i = 0; i < 16; ++i) x[i] += start[i];
            unsigned char block[64];
            std::memcpy(block, x, sizeof(block));
            const std::size_t now = size - from < 64 ? size - from : 64;
            for (std::size_t i = 0; i < now; ++i) data[from + i] ^= block[i];
        }
    }
    unsigned char mix_[32], inner_[64], outer_[64];
};

// The same for the phone's page, after kScript.
inline constexpr const char* kPartScript = R"js(
const mix=(w,k,n)=>{for(let o=0,b=0;o<w.length;o+=16,b++){
 let x0=1634760805,x1=857760878,x2=2036477234,x3=1797285236,x4=k[0],x5=k[1],x6=k[2],x7=k[3],x8=k[4],x9=k[5],x10=k[6],x11=k[7],x12=b,x13=n,x14=0,x15=0;
 for(let i=0;i<10;i++){
x0=x0+x4|0;x12^=x0;x12=x12<<16|x12>>>16;x8=x8+x12|0;x4^=x8;x4=x4<<12|x4>>>20;x0=x0+x4|0;x12^=x0;x12=x12<<8|x12>>>24;x8=x8+x12|0;x4^=x8;x4=x4<<7|x4>>>25;
x1=x1+x5|0;x13^=x1;x13=x13<<16|x13>>>16;x9=x9+x13|0;x5^=x9;x5=x5<<12|x5>>>20;x1=x1+x5|0;x13^=x1;x13=x13<<8|x13>>>24;x9=x9+x13|0;x5^=x9;x5=x5<<7|x5>>>25;
x2=x2+x6|0;x14^=x2;x14=x14<<16|x14>>>16;x10=x10+x14|0;x6^=x10;x6=x6<<12|x6>>>20;x2=x2+x6|0;x14^=x2;x14=x14<<8|x14>>>24;x10=x10+x14|0;x6^=x10;x6=x6<<7|x6>>>25;
x3=x3+x7|0;x15^=x3;x15=x15<<16|x15>>>16;x11=x11+x15|0;x7^=x11;x7=x7<<12|x7>>>20;x3=x3+x7|0;x15^=x3;x15=x15<<8|x15>>>24;x11=x11+x15|0;x7^=x11;x7=x7<<7|x7>>>25;
x0=x0+x5|0;x15^=x0;x15=x15<<16|x15>>>16;x10=x10+x15|0;x5^=x10;x5=x5<<12|x5>>>20;x0=x0+x5|0;x15^=x0;x15=x15<<8|x15>>>24;x10=x10+x15|0;x5^=x10;x5=x5<<7|x5>>>25;
x1=x1+x6|0;x12^=x1;x12=x12<<16|x12>>>16;x11=x11+x12|0;x6^=x11;x6=x6<<12|x6>>>20;x1=x1+x6|0;x12^=x1;x12=x12<<8|x12>>>24;x11=x11+x12|0;x6^=x11;x6=x6<<7|x6>>>25;
x2=x2+x7|0;x13^=x2;x13=x13<<16|x13>>>16;x8=x8+x13|0;x7^=x8;x7=x7<<12|x7>>>20;x2=x2+x7|0;x13^=x2;x13=x13<<8|x13>>>24;x8=x8+x13|0;x7^=x8;x7=x7<<7|x7>>>25;
x3=x3+x4|0;x14^=x3;x14=x14<<16|x14>>>16;x9=x9+x14|0;x4^=x9;x4=x4<<12|x4>>>20;x3=x3+x4|0;x14^=x3;x14=x14<<8|x14>>>24;x9=x9+x14|0;x4^=x9;x4=x4<<7|x4>>>25;
}
w[o+0]^=x0+1634760805|0;w[o+1]^=x1+857760878|0;w[o+2]^=x2+2036477234|0;w[o+3]^=x3+1797285236|0;w[o+4]^=x4+k[0]|0;w[o+5]^=x5+k[1]|0;w[o+6]^=x6+k[2]|0;w[o+7]^=x7+k[3]|0;w[o+8]^=x8+k[4]|0;w[o+9]^=x9+k[5]|0;w[o+10]^=x10+k[6]|0;w[o+11]^=x11+k[7]|0;w[o+12]^=x12+b|0;w[o+13]^=x13+n|0;w[o+14]^=x14;w[o+15]^=x15;
}};
const KI=new Int32Array(K),WI=new Int32Array(64);
const blocks=(h,m,from,to)=>{for(let p=from;p<to;p+=64){
 for(let i=0,j=p;i<16;i++,j+=4)WI[i]=m[j]<<24|m[j+1]<<16|m[j+2]<<8|m[j+3];
 for(let i=16;i<64;i++){const x=WI[i-2],y=WI[i-15];
  WI[i]=((x>>>17|x<<15)^(x>>>19|x<<13)^x>>>10)+WI[i-7]+((y>>>7|y<<25)^(y>>>18|y<<14)^y>>>3)+WI[i-16]|0;}
 let a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],s=h[7];
 for(let i=0;i<64;i++){const t=s+((e>>>6|e<<26)^(e>>>11|e<<21)^(e>>>25|e<<7))+(e&f^~e&g)+KI[i]+WI[i]|0,
  u=((a>>>2|a<<30)^(a>>>13|a<<19)^(a>>>22|a<<10))+(a&b^a&c^b&c)|0;
  s=g;g=f;f=e;e=d+t|0;d=c;c=b;b=a;a=t+u|0;}
 h[0]=h[0]+a|0;h[1]=h[1]+b|0;h[2]=h[2]+c|0;h[3]=h[3]+d|0;h[4]=h[4]+e|0;h[5]=h[5]+f|0;h[6]=h[6]+g|0;h[7]=h[7]+s|0;}};
// A part as it is sent: mixed, its seal after it. room: 72 bytes before the part's own, up to 128 after them.
const part=(room,size,keys,n)=>{const all=new Uint8Array(room),v=new DataView(room),end=72+size;
 mix(new Int32Array(room,72,(size+63>>6)*16),keys.mix,n);
 all.set(keys.inner,0);v.setUint32(64,n,true);v.setUint32(68,0);
 const to=(end+8>>6)+1<<6;all.fill(0,end,to);all[end]=128;v.setUint32(to-4,end*8>>>0);v.setUint32(to-8,Math.floor(end/536870912));
 const h=new Int32Array(H);blocks(h,all,0,to);
 const last=new Uint8Array(128),z=new DataView(last.buffer);last.set(keys.outer,0);h.forEach((x,i)=>z.setInt32(64+4*i,x));
 last[96]=128;z.setUint32(124,768);const g=new Int32Array(H);blocks(g,last,0,128);g.forEach((x,i)=>v.setInt32(end+4*i,x));
 return all.subarray(72,end+32);};
const unhex=t=>Uint8Array.from(t.match(/../g),x=>parseInt(x,16));
const partKeys=(key,id)=>{const own=hex(hmac(key,'file:'+id)),s=new Uint8Array(64);s.set(hmac(own,'seal'));
 return{mix:new Int32Array(hmac(own,'mix').buffer),inner:s.map(x=>x^54),outer:s.map(x=>x^92)};};
)js";
} // namespace Eden::PhoneCipher
