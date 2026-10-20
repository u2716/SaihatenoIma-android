// Software x87/SSE helpers for hosts without x87 (ARM64), selected with
// WR_SOFT_FP. They export the same wr_x87_* / wr_sse_* symbols as the native
// x64 helpers and work on the same FXSAVE image: FCW/FSW/abridged tag at the
// start, ST(0)..ST(7) as 80-bit values at 32+16*i, XMM registers at 160+16*i.
// Arithmetic uses long double (80-bit on x86, binary128 on AArch64), so
// results are at least as precise as the x87's 64-bit significand; precision
// control and exact x87 rounding of intermediate results are not modelled.
#include "winrecomp/memory.hpp"
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
namespace {
using U32=std::uint32_t;using LD=long double;
[[noreturn]] void fail(const std::string& what){throw wr::GuestFault(wr::FaultKind::unsupported,0,"soft FP: "+what);}

// ---- 80-bit extended <-> long double ------------------------------------------
LD from80(const std::uint8_t* p){
    std::uint64_t mant;std::memcpy(&mant,p,8);const unsigned se=p[8]|(p[9]<<8);const bool neg=se&0x8000;const int exp=int(se&0x7fff);
    LD v;
    if(exp==0 && mant==0)v=0;
    else if(exp==0x7fff)v=(mant<<1)==0?std::numeric_limits<LD>::infinity():std::numeric_limits<LD>::quiet_NaN();
    else v=std::ldexp(LD(mant),(exp?exp:1)-16383-63);
    return neg?-v:v;
}
void to80(LD v,std::uint8_t* p){
    std::uint64_t mant=0;unsigned se=std::signbit(v)?0x8000u:0;
    if(std::isnan(v)){mant=0xC000000000000000ull;se|=0x7fff;}
    else if(std::isinf(v)){mant=0x8000000000000000ull;se|=0x7fff;}
    else if(v!=0){
        int e;const LD m=std::frexp(std::fabs(v),&e);   // m in [0.5,1)
        int exp=e-1+16383;
        if(exp<=0){mant=std::uint64_t(std::ldexp(m,63+exp));exp=0;}   // denormal
        else{
            LD scaled=std::nearbyint(std::ldexp(m,64));
            if(scaled>=std::ldexp(LD(1),64)){scaled=std::ldexp(LD(1),63);++exp;}
            mant=std::uint64_t(scaled);
            if(exp>=0x7fff){mant=0x8000000000000000ull;exp=0x7fff;}
        }
        se|=unsigned(exp);
    }
    std::memcpy(p,&mant,8);p[8]=std::uint8_t(se);p[9]=std::uint8_t(se>>8);
}

struct Fpu {
    std::uint8_t* f;LD st[8];bool valid[8];unsigned top;
    explicit Fpu(void* fx):f(static_cast<std::uint8_t*>(fx)){
        top=(sw()>>11)&7;
        for(unsigned i=0;i<8;++i){valid[i]=(f[4]>>((top+i)&7))&1;st[i]=from80(f+32+16*i);}
    }
    void commit(){
        set_sw((sw()&~0x3800u)|(top<<11));std::uint8_t tag=0;
        for(unsigned i=0;i<8;++i){if(valid[i]){tag|=std::uint8_t(1u<<((top+i)&7));to80(st[i],f+32+16*i);}else std::memset(f+32+16*i,0,10);}
        f[4]=tag;
    }
    unsigned cw() const{return f[0]|(f[1]<<8);}
    unsigned sw() const{return f[2]|(f[3]<<8);}
    void set_sw(unsigned v){f[2]=std::uint8_t(v);f[3]=std::uint8_t(v>>8);}
    void flag(unsigned bits){set_sw(sw()|bits);}
    void cc(bool c0,bool c1,bool c2,bool c3){set_sw((sw()&~0x4700u)|(c0?0x100:0)|(c1?0x200:0)|(c2?0x400:0)|(c3?0x4000:0));}
    LD get(unsigned i){if(!valid[i]){flag(0x41);return std::numeric_limits<LD>::quiet_NaN();}return st[i];}   // IE|SF on underflow
    void set(unsigned i,LD v){st[i]=v;valid[i]=true;}
    void push(LD v){
        if(valid[7])flag(0x241);   // overflow: IE|SF|C1
        for(unsigned i=7;i>0;--i){st[i]=st[i-1];valid[i]=valid[i-1];}
        top=(top+7)&7;st[0]=v;valid[0]=true;
    }
    void pop(){for(unsigned i=0;i<7;++i){st[i]=st[i+1];valid[i]=valid[i+1];}valid[7]=false;top=(top+1)&7;}
    LD round(LD v) const{
        switch((cw()>>10)&3){case 0:return std::nearbyint(v);case 1:return std::floor(v);case 2:return std::ceil(v);default:return std::trunc(v);}
    }
    void compare(LD a,LD b,bool ordered){
        if(std::isnan(a) || std::isnan(b)){cc(true,false,true,true);if(ordered)flag(1);return;}
        cc(a<b,false,false,a==b);
    }
};
// Arithmetic selected by ModRM.reg (D8/DA/DC/DE memory forms and D8/DC/DE register forms).
LD arith(unsigned op,LD a,LD b,Fpu& f){
    switch(op){
    case 0:return a+b;case 1:return a*b;case 4:return a-b;case 5:return b-a;
    case 6:if(b==0 && a==a && !std::isinf(a))f.flag(4);return a/b;
    case 7:if(a==0 && b==b && !std::isinf(b))f.flag(4);return b/a;
    default:fail("arith "+std::to_string(op));
    }
}
template<class T> T to_int(Fpu& f,LD v){
    const LD r=f.round(v);
    if(std::isnan(r) || r<LD(std::numeric_limits<T>::min()) || r>LD(std::numeric_limits<T>::max())){f.flag(1);return std::numeric_limits<T>::min();}
    return T(r);
}
template<class T> T load(const void* p){T v;std::memcpy(&v,p,sizeof v);return v;}
template<class T> void store(void* p,T v){std::memcpy(p,&v,sizeof v);}
void set_eflags(U32* fl,bool zf,bool pf,bool cf){*fl=(*fl&~U32(0x8d5))|(zf?0x40:0)|(pf?0x4:0)|(cf?0x1:0);}   // FCOMI clears OF/SF/AF

void x87_memory(unsigned opcode,unsigned digit,void* fx,void* operand,U32*){
    Fpu f(fx);
    auto* o=static_cast<std::uint8_t*>(operand);
    switch(opcode){
    case 0xD8:case 0xDC:case 0xDA:case 0xDE:{
        const LD m=opcode==0xD8?LD(load<float>(o)):opcode==0xDC?LD(load<double>(o)):opcode==0xDA?LD(load<std::int32_t>(o)):LD(load<std::int16_t>(o));
        const LD a=f.get(0);
        if(digit==2 || digit==3){f.compare(a,m,true);if(digit==3)f.pop();}
        else f.set(0,arith(digit,a,m,f));
        break;}
    case 0xD9:
        if(digit==0){const U32 bits=load<U32>(o);if((bits&0x7f800000u)==0x7f800000u && (bits&0x7fffffu) && !(bits&0x400000u))f.flag(1);f.push(LD(load<float>(o)));}   // SNaN -> IE
        else if(digit==2 || digit==3){store<float>(o,float(f.get(0)));if(digit==3)f.pop();}
        else if(digit==5){f.f[0]=o[0];f.f[1]=o[1];}   // FLDCW
        else if(digit==7){o[0]=f.f[0];o[1]=f.f[1];}   // FNSTCW
        else fail("D9 /"+std::to_string(digit));
        break;
    case 0xDB:
        if(digit==0)f.push(LD(load<std::int32_t>(o)));
        else if(digit==1){const auto rc=f.cw();f.f[1]|=0x0c;store<std::int32_t>(o,to_int<std::int32_t>(f,f.get(0)));f.f[0]=std::uint8_t(rc);f.f[1]=std::uint8_t(rc>>8);f.pop();}
        else if(digit==2 || digit==3){store<std::int32_t>(o,to_int<std::int32_t>(f,f.get(0)));if(digit==3)f.pop();}
        else if(digit==5)f.push(from80(o));
        else if(digit==7){to80(f.get(0),o);f.pop();}
        else fail("DB /"+std::to_string(digit));
        break;
    case 0xDD:
        if(digit==0){const auto bits=load<std::uint64_t>(o);if((bits&0x7ff0000000000000ull)==0x7ff0000000000000ull && (bits&0xfffffffffffffull) && !(bits&0x8000000000000ull))f.flag(1);f.push(LD(load<double>(o)));}
        else if(digit==1){const auto rc=f.cw();f.f[1]|=0x0c;store<std::int64_t>(o,to_int<std::int64_t>(f,f.get(0)));f.f[0]=std::uint8_t(rc);f.f[1]=std::uint8_t(rc>>8);f.pop();}
        else if(digit==2 || digit==3){store<double>(o,double(f.get(0)));if(digit==3)f.pop();}
        else if(digit==7){o[0]=f.f[2];o[1]=std::uint8_t(((f.sw()&~0x3800u)|(f.top<<11))>>8);}   // FNSTSW m16
        else fail("DD /"+std::to_string(digit));
        break;
    case 0xDF:
        if(digit==0)f.push(LD(load<std::int16_t>(o)));
        else if(digit==1){const auto rc=f.cw();f.f[1]|=0x0c;store<std::int16_t>(o,to_int<std::int16_t>(f,f.get(0)));f.f[0]=std::uint8_t(rc);f.f[1]=std::uint8_t(rc>>8);f.pop();}
        else if(digit==2 || digit==3){store<std::int16_t>(o,to_int<std::int16_t>(f,f.get(0)));if(digit==3)f.pop();}
        else if(digit==5)f.push(LD(load<std::int64_t>(o)));
        else if(digit==7){store<std::int64_t>(o,to_int<std::int64_t>(f,f.get(0)));f.pop();}
        else fail("DF /"+std::to_string(digit));
        break;
    default:fail("opcode");
    }
    f.commit();
}
void x87_register(unsigned opcode,unsigned modrm,void* fx,U32* fl){
    Fpu f(fx);const unsigned i=modrm&7,reg=(modrm>>3)&7;
    auto fcmov=[&](bool cond){if(cond)f.set(0,f.get(i));};
    const bool cf=*fl&1,zf=*fl&0x40,pf=*fl&4;
    switch(opcode){
    case 0xD8:
        if(reg==2 || reg==3){f.compare(f.get(0),f.get(i),true);if(reg==3)f.pop();}
        else f.set(0,arith(reg,f.get(0),f.get(i),f));
        break;
    case 0xDC:case 0xDE:{
        if(opcode==0xDE && modrm==0xD9){f.compare(f.get(0),f.get(1),true);f.pop();f.pop();break;}   // FCOMPP
        if(reg==2 || reg==3)fail("DC/DE compare form");
        // Destination ST(i): FADD/FMUL ST(i),ST0; E0 FSUBR, E8 FSUB, F0 FDIVR, F8 FDIV.
        const LD a=f.get(i),b=f.get(0);LD r;
        switch(reg){case 0:r=a+b;break;case 1:r=a*b;break;case 4:r=b-a;break;case 5:r=a-b;break;case 6:if(a==0)f.flag(4);r=b/a;break;default:if(b==0)f.flag(4);r=a/b;break;}
        f.set(i,r);if(opcode==0xDE)f.pop();
        break;}
    case 0xD9:
        if(modrm<0xC8){const LD v=f.get(i);f.push(v);break;}
        if(modrm<0xD0){const LD a=f.get(0),b=f.get(i);f.set(0,b);f.set(i,a);break;}
        switch(modrm){
        case 0xD0:break;
        case 0xE0:f.set(0,-f.get(0));break;
        case 0xE1:f.set(0,std::fabs(f.get(0)));break;
        case 0xE4:f.compare(f.get(0),0,true);break;
        case 0xE5:{const LD v=f.st[0];const bool sign=std::signbit(v);
            if(!f.valid[0])f.cc(true,sign,false,true);
            else if(std::isnan(v))f.cc(true,sign,false,false);
            else if(std::isinf(v))f.cc(true,sign,true,false);
            else if(v==0)f.cc(false,sign,false,true);
            else f.cc(false,sign,true,false);
            break;}
        case 0xE8:f.push(1);break;
        case 0xE9:f.push(std::log2(LD(10)));break;
        case 0xEA:f.push(std::log2(std::exp(LD(1))));break;
        case 0xEB:f.push(LD(3.141592653589793238462643383279502884L));break;
        case 0xEC:f.push(std::log10(LD(2)));break;
        case 0xED:f.push(std::log(LD(2)));break;
        case 0xEE:f.push(0);break;
        case 0xF0:f.set(0,std::exp2(f.get(0))-1);break;
        case 0xF1:{const LD x=f.get(0),y=f.get(1);f.pop();f.set(0,y*std::log2(x));break;}
        case 0xF2:{const LD x=f.get(0);f.set(0,std::tan(x));f.push(1);f.cc(false,false,false,false);break;}
        case 0xF3:{const LD x=f.get(0),y=f.get(1);f.pop();f.set(0,std::atan2(y,x));break;}
        case 0xF4:{const LD x=f.get(0);int e=0;const LD m=x==0?x:std::frexp(x,&e)*2;f.set(0,x==0?-std::numeric_limits<LD>::infinity():LD(e-1));f.push(m);break;}
        case 0xF5:case 0xF8:{const LD a=f.get(0),b=f.get(1);const LD r=modrm==0xF8?std::fmod(a,b):std::remainder(a,b);
            const auto q=std::uint64_t(std::fabs(std::trunc((a-r)/b)));f.set(0,r);f.cc(q&2,q&1,false,q&4);break;}
        case 0xF6:f.top=(f.top+7)&7;{LD t=f.st[7];bool vv=f.valid[7];for(unsigned k=7;k>0;--k){f.st[k]=f.st[k-1];f.valid[k]=f.valid[k-1];}f.st[0]=t;f.valid[0]=vv;}break;
        case 0xF7:{LD t=f.st[0];bool vv=f.valid[0];for(unsigned k=0;k<7;++k){f.st[k]=f.st[k+1];f.valid[k]=f.valid[k+1];}f.st[7]=t;f.valid[7]=vv;f.top=(f.top+1)&7;}break;
        case 0xF9:{const LD x=f.get(0),y=f.get(1);f.pop();f.set(0,y*std::log2(x+1));break;}
        case 0xFA:{const LD x=f.get(0);if(x<0)f.flag(1);f.set(0,std::sqrt(x));break;}
        case 0xFB:{const LD x=f.get(0);f.set(0,std::sin(x));f.push(std::cos(x));f.cc(false,false,false,false);break;}
        case 0xFC:f.set(0,f.round(f.get(0)));break;
        case 0xFD:f.set(0,std::ldexp(f.get(0),int(std::trunc(f.get(1)))));break;
        case 0xFE:f.set(0,std::sin(f.get(0)));f.cc(false,false,false,false);break;
        case 0xFF:f.set(0,std::cos(f.get(0)));f.cc(false,false,false,false);break;
        default:fail("D9 "+std::to_string(modrm));
        }
        break;
    case 0xDA:
        if(modrm==0xE9){f.compare(f.get(0),f.get(1),false);f.pop();f.pop();break;}   // FUCOMPP
        switch(reg){case 0:fcmov(cf);break;case 1:fcmov(zf);break;case 2:fcmov(cf||zf);break;case 3:fcmov(pf);break;default:fail("DA "+std::to_string(modrm));}
        break;
    case 0xDB:
        if(modrm==0xE2 || modrm==0xE3)fail("FNCLEX/FNINIT reach a helper");
        if(reg>=5 && reg<=6){const LD a=f.get(0),b=f.get(i);   // FUCOMI / FCOMI
            if(std::isnan(a) || std::isnan(b)){set_eflags(fl,true,true,true);if(reg==6)f.flag(1);}else set_eflags(fl,a==b,false,a<b);break;}
        switch(reg){case 0:fcmov(!cf);break;case 1:fcmov(!zf);break;case 2:fcmov(!cf && !zf);break;case 3:fcmov(!pf);break;default:fail("DB "+std::to_string(modrm));}
        break;
    case 0xDD:
        switch(reg){
        case 0:f.valid[i]=false;break;                          // FFREE
        case 2:f.set(i,f.get(0));break;                          // FST
        case 3:f.set(i,f.get(0));f.pop();break;                  // FSTP
        case 4:f.compare(f.get(0),f.get(i),false);break;         // FUCOM
        case 5:f.compare(f.get(0),f.get(i),false);f.pop();break; // FUCOMP
        default:fail("DD "+std::to_string(modrm));
        }
        break;
    case 0xDF:
        if(modrm==0xE0)break;   // FNSTSW AX is lifted directly
        if(reg==5 || reg==6){const LD a=f.get(0),b=f.get(i);   // FUCOMIP / FCOMIP
            if(std::isnan(a) || std::isnan(b)){set_eflags(fl,true,true,true);if(reg==6)f.flag(1);}else set_eflags(fl,a==b,false,a<b);f.pop();break;}
        fail("DF "+std::to_string(modrm));
    default:fail("opcode");
    }
    f.commit();
}

// ---- SSE: moves, logic and scalar/packed float arithmetic --------------------------
std::uint8_t* xmm(void* fx,unsigned r){return static_cast<std::uint8_t*>(fx)+160+16*r;}
U32 mxcsr_flags=0;   // exception flags raised by the current SSE helper
template<class T,int N> void lanes(std::uint8_t* d,const std::uint8_t* s,unsigned opcode,U32* fl){
    for(int k=0;k<N;++k){
        T a,b;std::memcpy(&a,d+k*sizeof(T),sizeof a);std::memcpy(&b,s+k*sizeof(T),sizeof b);T r;
        switch(opcode){
        case 0x58:r=a+b;break;case 0x59:r=a*b;break;case 0x5C:r=a-b;break;case 0x5E:if(b==0 && a==a && a!=0)mxcsr_flags|=4;r=a/b;break;
        case 0x5D:r=(a<b)?a:b;break;case 0x5F:r=(a>b)?a:b;break;case 0x51:r=std::sqrt(b);break;
        case 0x2E:case 0x2F:if(a!=a || b!=b)set_eflags(fl,true,true,true);else set_eflags(fl,a==b,false,a<b);return;
        default:fail("SSE arith "+std::to_string(opcode));
        }
        if(r!=r && a==a && b==b)mxcsr_flags|=1;
        std::memcpy(d+k*sizeof(T),&r,sizeof r);
    }
}
void sse(unsigned prefix,unsigned opcode,int reg,int rm,void* fx,void* operand,U32* fl){
    std::uint8_t* d=xmm(fx,unsigned(reg));std::uint8_t src[16];
    const std::uint8_t* s=rm>=0?xmm(fx,unsigned(rm)):static_cast<std::uint8_t*>(operand);std::memcpy(src,s,16);
    const unsigned scalar=prefix==0xF3?4:prefix==0xF2?8:16;
    switch(opcode){
    case 0x10:case 0x28:case 0x6F:   // loads/moves into reg
        if(rm<0 && scalar<16){std::memset(d,0,16);std::memcpy(d,src,scalar);}else std::memcpy(d,src,scalar<16?scalar:16);
        return;
    case 0x11:case 0x29:case 0x7F:   // stores/moves from reg
        if(rm>=0)std::memcpy(xmm(fx,unsigned(rm)),d,scalar<16?scalar:16);else std::memcpy(operand,d,scalar<16?scalar:16);
        return;
    case 0x54:for(int k=0;k<16;++k)d[k]&=src[k];return;
    case 0x55:for(int k=0;k<16;++k)d[k]=std::uint8_t(~d[k]&src[k]);return;
    case 0x56:for(int k=0;k<16;++k)d[k]|=src[k];return;
    case 0x57:case 0xEF:for(int k=0;k<16;++k)d[k]^=src[k];return;
    case 0x5A:   // cvtss2sd / cvtsd2ss / cvtps2pd / cvtpd2ps
        if(prefix==0xF3){float a;std::memcpy(&a,src,4);double r=a;std::memcpy(d,&r,8);}
        else if(prefix==0xF2){double a;std::memcpy(&a,src,8);float r=float(a);std::memcpy(d,&r,4);}
        else if(prefix==0){float a[2];std::memcpy(a,src,8);double r[2]={a[0],a[1]};std::memcpy(d,r,16);}
        else{double a[2];std::memcpy(a,src,16);float r[4]={float(a[0]),float(a[1]),0,0};std::memcpy(d,r,16);}
        return;
    default:break;
    }
    mxcsr_flags=0;
    struct Commit{void* fx;~Commit(){auto* m=static_cast<std::uint8_t*>(fx)+24;m[0]=std::uint8_t(m[0]|mxcsr_flags);}} commit{fx};
    if(prefix==0xF3)lanes<float,1>(d,src,opcode,fl);
    else if(prefix==0xF2)lanes<double,1>(d,src,opcode,fl);
    else if(opcode==0x2E || opcode==0x2F){if(prefix==0x66)lanes<double,1>(d,src,opcode,fl);else lanes<float,1>(d,src,opcode,fl);}
    else if(prefix==0x66)lanes<double,2>(d,src,opcode,fl);
    else lanes<float,4>(d,src,opcode,fl);
}
}
#define WR_X87_M(op,d) extern "C" void wr_x87_##op##_m##d(void* f,void* o,U32* fl){x87_memory(op,d,f,o,fl);}
#define WR_X87_R(op,r) extern "C" void wr_x87_##op##_r##r(void* f,void*,U32* fl){x87_register(op,r,f,fl);}
#define WR_SSE_R(p,op,r) extern "C" void wr_sse_##p##_##op##_r##r(void* f,void* o,U32* fl){sse(p,op,(r)>>3,(r)&7,f,o,fl);}
#define WR_SSE_M(p,op,d) extern "C" void wr_sse_##p##_##op##_m##d(void* f,void* o,U32* fl){sse(p,op,d,-1,f,o,fl);}
#include "soft_fp_symbols.inc"
