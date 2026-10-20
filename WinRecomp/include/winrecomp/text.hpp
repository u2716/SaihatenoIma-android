#pragma once
// Host-independent CP932 (Shift-JIS) <-> Unicode helpers for the portable
// runtime paths; Windows-only code keeps using MultiByteToWideChar.
#include "winrecomp/cp932_table.hpp"
#include "winrecomp/cp936_table.hpp"
#include <string>
namespace wr::text {
// Unicode code unit for a CP932 character: one byte, or (lead<<8)|trail.
inline char16_t cp932_char(std::uint32_t code){
    if(code<0x100)return char16_t(cp932::single[code]);
    const std::uint8_t lead=std::uint8_t(code>>8),trail=std::uint8_t(code);
    if(!cp932::lead(lead) || trail<0x40 || trail>0xFC)return 0;
    return char16_t(cp932::pair[cp932::lead_index(lead)][trail-0x40]);
}
inline std::u16string cp932_to_u16(const std::string& s){
    std::u16string out;
    for(std::size_t i=0;i<s.size();++i){
        const auto b=std::uint8_t(s[i]);
        if(cp932::lead(b) && i+1<s.size()){const auto c=cp932_char((std::uint32_t(b)<<8)|std::uint8_t(s[i+1]));out.push_back(c?c:u'・');++i;}
        else{const auto c=cp932::single[b];out.push_back(c?char16_t(c):u'・');}
    }
    return out;
}
inline std::string u16_to_utf8(const std::u16string& w){
    std::string out;
    for(std::size_t i=0;i<w.size();++i){
        std::uint32_t c=w[i];
        if(c>=0xD800 && c<0xDC00 && i+1<w.size() && w[i+1]>=0xDC00 && w[i+1]<0xE000){c=0x10000+((c-0xD800)<<10)+(w[i+1]-0xDC00);++i;}
        if(c<0x80)out.push_back(char(c));
        else if(c<0x800){out.push_back(char(0xC0|(c>>6)));out.push_back(char(0x80|(c&0x3F)));}
        else if(c<0x10000){out.push_back(char(0xE0|(c>>12)));out.push_back(char(0x80|((c>>6)&0x3F)));out.push_back(char(0x80|(c&0x3F)));}
        else{out.push_back(char(0xF0|(c>>18)));out.push_back(char(0x80|((c>>12)&0x3F)));out.push_back(char(0x80|((c>>6)&0x3F)));out.push_back(char(0x80|(c&0x3F)));}
    }
    return out;
}
inline std::string cp932_to_utf8(const std::string& s){return u16_to_utf8(cp932_to_u16(s));}
// ---- game-text code page (932 Shift-JIS or 936 GBK; anything else = single bytes) ----
inline bool lead_byte(unsigned cp,std::uint8_t b){return cp==932?cp932::lead(b):cp==936?cp936::lead(b):false;}
inline char16_t decode_char(unsigned cp,std::uint32_t code){
    if(cp==932)return cp932_char(code);
    if(code<0x80)return char16_t(code);
    if(cp==936){
        if(code==0x80)return u'€';
        if(code<0x100)return 0;
        const std::uint8_t lead=std::uint8_t(code>>8),trail=std::uint8_t(code);
        if(!cp936::lead(lead) || trail<0x40 || trail>0xFE)return 0;
        return char16_t(cp936::pair[lead-0x81][trail-0x40]);
    }
    return char16_t(code&0xff);
}
inline std::u16string decode(unsigned cp,const std::string& s){
    std::u16string out;
    for(std::size_t i=0;i<s.size();++i){
        const auto b=std::uint8_t(s[i]);std::uint32_t code=b;
        if(lead_byte(cp,b) && i+1<s.size())code=(std::uint32_t(b)<<8)|std::uint8_t(s[++i]);
        const auto c=decode_char(cp,code);out.push_back(c?c:u'・');
    }
    return out;
}
inline std::string to_utf8(unsigned cp,const std::string& s){return u16_to_utf8(decode(cp,s));}
// Unicode -> CP932 (reverse lookup, built on first use).
std::string u16_to_cp932(const std::u16string& w);
}
