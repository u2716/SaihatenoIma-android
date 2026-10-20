// Virtual (headless) Win32 dialogs. DialogBoxParamA builds the dialog from the
// guest image's RT_DIALOG template, runs the guest dialog procedure against
// in-memory controls and accepts it with IDOK (falling back to IDCANCEL), so
// the program continues with the template's defaults and no host window is
// created. Dialog and control handles live in their own token range
// (0xD0000000 | dialog<<16 | control id) and the USER32 functions a dialog
// procedure uses are wrapped to recognise them.
#include "winrecomp/process.hpp"
#include "winrecomp/resources.hpp"
#include "winrecomp/text.hpp"
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <map>
#include <memory>
namespace wr {
namespace {
constexpr U32 WM_SETTEXT=0x0C,WM_GETTEXT=0x0D,WM_GETTEXTLENGTH=0x0E,WM_INITDIALOG=0x110,WM_COMMAND=0x111,BM_GETCHECK=0xF0,BM_SETCHECK=0xF1,IDOK=1,IDCANCEL=2,DS_SETFONT=0x40;
constexpr U32 TOKEN_BASE=0xD0000000u, TOKEN_MASK=0xF0000000u;
struct Control { std::string cls,text;U32 checked{}; };
struct Dialog { U32 token{},proc{},result{};bool ended{};std::map<U32,Control> controls;std::string title; };
struct State { std::map<U32,std::shared_ptr<Dialog>> dialogs;U32 next{1};U32 focus{}; };

bool is_token(U32 h){return (h&TOKEN_MASK)==TOKEN_BASE;}
std::string narrow(Process& p,const std::u16string& w){
    if(w.empty())return {};
    if(p.options.ansi_code_page==932)return text::u16_to_cp932(w);
    std::string s;for(char16_t c:w)s.push_back(c<0x100?char(c):'?');return s;
}
// Parses DLGTEMPLATE / DLGTEMPLATEEX: caption plus each control's id, class and text.
void parse(Process& p,std::span<const std::uint8_t> b,Dialog& d){
    std::size_t at=0;
    auto need=[&](std::size_t n){if(at+n>b.size())throw GuestFault(FaultKind::unsupported,p.cpu.eip,"truncated dialog template");};
    auto u16=[&]{need(2);const U32 v=b[at]|(U32(b[at+1])<<8);at+=2;return v;};
    auto u32=[&]{const U32 lo=u16();return lo|(u16()<<16);};
    auto sz=[&]{std::u16string s;for(;;){const auto c=u16();if(!c)break;s.push_back(char16_t(c));}return s;};
    auto sz_or_ord=[&](U32* ordinal)->std::u16string{need(2);if(b[at]==0xff && b[at+1]==0xff){at+=2;const auto v=u16();if(ordinal)*ordinal=v;return {};}if(b[at]==0 && b[at+1]==0){at+=2;return {};}return sz();};
    auto align=[&]{at=(at+3)&~std::size_t(3);};
    const bool ex=b.size()>=4 && b[0]==1 && b[1]==0 && b[2]==0xff && b[3]==0xff;
    U32 style{},count{};
    if(ex){at=4;u32();u32();style=u32();count=u16();}else{style=u32();u32();count=u16();}
    for(int i=0;i<4;++i)u16();             // x, y, cx, cy
    sz_or_ord(nullptr);sz_or_ord(nullptr);   // menu, class
    d.title=narrow(p,sz());
    if(style&DS_SETFONT){u16();if(ex){u16();need(2);at+=2;}sz();}
    for(U32 i=0;i<count;++i){
        align();U32 id{};
        if(ex){u32();u32();u32();for(int k=0;k<4;++k)u16();id=u32();}
        else{u32();u32();for(int k=0;k<4;++k)u16();id=u16();}
        U32 ordinal{};auto cls=sz_or_ord(&ordinal);U32 text_ord{};auto text=sz_or_ord(&text_ord);
        const auto extra=u16();need(extra);at+=extra;
        Control c;
        if(cls.empty()){switch(ordinal){case 0x80:c.cls="Button";break;case 0x81:c.cls="Edit";break;case 0x82:c.cls="Static";break;case 0x83:c.cls="ListBox";break;case 0x84:c.cls="ScrollBar";break;case 0x85:c.cls="ComboBox";break;default:c.cls="?";}}
        else c.cls=narrow(p,cls);
        c.text=narrow(p,text);
        d.controls[id&0xffff]=c;
    }
}
}
void install_vdialog(Process& p){
    auto st=std::make_shared<State>();
    auto arg=[](Process& q,unsigned i){return q.argument(i);};
    auto dialog_of=[st](U32 h)->std::shared_ptr<Dialog>{auto it=st->dialogs.find(h&0xFFFF0000u);return it==st->dialogs.end()?nullptr:it->second;};
    auto write_text=[](Process& q,U32 out,U32 size,const std::string& s){if(!size)return 0u;auto t=s;if(t.size()>=size)t.resize(size-1);std::vector<std::uint8_t> v(t.begin(),t.end());v.push_back(0);q.memory.copy_in(out,v);return U32(t.size());};
    auto call=[st](Process& q,const std::shared_ptr<Dialog>& d,U32 msg,U32 w,U32 l){const std::array<U32,4> a{d->token,msg,w,l};return q.callback(d->proc,a);};
    // Messages sent to a virtual control.
    auto control_message=[write_text](Process& q,Control& c,U32 msg,U32 w,U32 l)->U32{
        switch(msg){
        case WM_SETTEXT:c.text=l?q.read_string(l,4096):std::string();return 1;
        case WM_GETTEXT:return write_text(q,l,w,c.text);
        case WM_GETTEXTLENGTH:return U32(c.text.size());
        case BM_GETCHECK:return c.checked;
        case BM_SETCHECK:c.checked=w;return 0;
        default:return 0;   // EM_LIMITTEXT, EM_SETSEL, WM_SETFONT, ...
        }
    };
    p.register_api("user32.dll","DialogBoxParamA",5,[=](Process& q){
        const U32 inst=arg(q,0),name=arg(q,1),proc=arg(q,3),param=arg(q,4);
        if(name<0x10000 && std::find(q.options.skipped_dialogs.begin(),q.options.skipped_dialogs.end(),name)!=q.options.skipped_dialogs.end())return U32(IDCANCEL);
        if(inst && inst!=q.image_base)throw GuestFault(FaultKind::unsupported,q.cpu.eip,"dialog from a foreign module");
        ResourceName rn;if(name<0x10000)rn=std::uint16_t(name);else{std::u16string s;for(char c:q.read_string(name,256))s.push_back(char16_t(std::toupper(static_cast<unsigned char>(c))));rn=s;}
        auto res=find_resource(q.source_image(),std::uint16_t(5),rn,0x411);if(!res)res=find_resource(q.source_image(),std::uint16_t(5),rn);
        if(!res){q.set_error(1814);return 0xffffffffu;}
        auto d=std::make_shared<Dialog>();d->proc=proc;d->token=TOKEN_BASE|((st->next++&0xfff)<<16);
        parse(q,resource_bytes(q.source_image(),*res),*d);st->dialogs[d->token]=d;
        if(std::getenv("WINRECOMP_TRACE_DIALOG"))std::fprintf(stderr,"[dialog] %u open, %zu controls\n",name,d->controls.size());
        call(q,d,WM_INITDIALOG,0,param);
        if(!d->ended)call(q,d,WM_COMMAND,IDOK,d->token|IDOK);
        if(!d->ended)call(q,d,WM_COMMAND,IDCANCEL,d->token|IDCANCEL);
        st->dialogs.erase(d->token);
        if(std::getenv("WINRECOMP_TRACE_DIALOG"))std::fprintf(stderr,"[dialog] %u -> %u\n",name,d->ended?d->result:IDCANCEL);
        return d->ended?d->result:U32(IDCANCEL);
    });
    p.register_api("user32.dll","EndDialog",2,[=](Process& q){auto d=dialog_of(arg(q,0));if(!d)return 0u;d->ended=true;d->result=arg(q,1);return 1u;});
    p.register_api("user32.dll","GetDlgItem",2,[=](Process& q){auto d=dialog_of(arg(q,0));const U32 id=arg(q,1)&0xffff;if(!d || !d->controls.contains(id)){q.set_error(1421);return 0u;}return d->token|id;});
    p.register_api("user32.dll","GetDlgCtrlID",1,[=](Process& q){const U32 h=arg(q,0);return is_token(h)?h&0xffff:0u;});
    p.register_api("user32.dll","GetDlgItemTextA",4,[=](Process& q){auto d=dialog_of(arg(q,0));if(!d)return 0u;auto it=d->controls.find(arg(q,1)&0xffff);return write_text(q,arg(q,2),arg(q,3),it==d->controls.end()?std::string():it->second.text);});
    p.register_api("user32.dll","SetDlgItemTextA",3,[=](Process& q){auto d=dialog_of(arg(q,0));if(!d)return 0u;d->controls[arg(q,1)&0xffff].text=arg(q,2)?q.read_string(arg(q,2),4096):std::string();return 1u;});
    p.register_api("user32.dll","GetDlgItemInt",4,[=](Process& q){auto d=dialog_of(arg(q,0));if(arg(q,2))q.memory.store(arg(q,2),d?1u:0u,32);if(!d)return 0u;auto it=d->controls.find(arg(q,1)&0xffff);return it==d->controls.end()?0u:U32(std::strtol(it->second.text.c_str(),nullptr,10));});
    p.register_api("user32.dll","SetDlgItemInt",4,[=](Process& q){auto d=dialog_of(arg(q,0));if(!d)return 0u;const U32 v=arg(q,2);d->controls[arg(q,1)&0xffff].text=arg(q,3)?std::to_string(std::int32_t(v)):std::to_string(v);return 1u;});
    p.register_api("user32.dll","CheckDlgButton",3,[=](Process& q){auto d=dialog_of(arg(q,0));if(!d)return 0u;d->controls[arg(q,1)&0xffff].checked=arg(q,2);return 1u;});
    p.register_api("user32.dll","IsDlgButtonChecked",2,[=](Process& q){auto d=dialog_of(arg(q,0));if(!d)return 0u;auto it=d->controls.find(arg(q,1)&0xffff);return it==d->controls.end()?0u:it->second.checked;});
    p.register_api("user32.dll","CheckRadioButton",4,[=](Process& q){auto d=dialog_of(arg(q,0));if(!d)return 0u;for(U32 i=arg(q,1);i<=arg(q,2) && i<0x10000;++i)if(d->controls.contains(i))d->controls[i].checked=i==arg(q,3);return 1u;});
    p.register_api("user32.dll","SendDlgItemMessageA",5,[=](Process& q){auto d=dialog_of(arg(q,0));if(!d)return 0u;return control_message(q,d->controls[arg(q,1)&0xffff],arg(q,2),arg(q,3),arg(q,4));});
    // Existing USER32 functions: virtual handles are served here, others pass through.
    auto wrap=[&](const char* name,std::function<U32(Process&,const std::shared_ptr<Dialog>&,U32)> virt){
        p.wrap_api("user32.dll",name,[=](Process& q,const std::function<U32(Process&)>& prev){const U32 h=arg(q,0);if(!is_token(h))return prev(q);auto d=dialog_of(h);if(!d){q.set_error(1400);return 0u;}return virt(q,d,h);});
    };
    wrap("SetWindowTextA",[=](Process& q,const std::shared_ptr<Dialog>& d,U32 h){const auto s=arg(q,1)?q.read_string(arg(q,1),4096):std::string();if(h==d->token)d->title=s;else d->controls[h&0xffff].text=s;return 1u;});
    wrap("GetWindowTextA",[=](Process& q,const std::shared_ptr<Dialog>& d,U32 h){return write_text(q,arg(q,1),arg(q,2),h==d->token?d->title:d->controls[h&0xffff].text);});
    wrap("SendMessageA",[=](Process& q,const std::shared_ptr<Dialog>& d,U32 h){if(h==d->token)return call(q,d,arg(q,1),arg(q,2),arg(q,3));return control_message(q,d->controls[h&0xffff],arg(q,1),arg(q,2),arg(q,3));});
    wrap("SetFocus",[=](Process&,const std::shared_ptr<Dialog>&,U32 h){const U32 old=st->focus;st->focus=h;return old;});
    wrap("ShowWindow",[](Process&,const std::shared_ptr<Dialog>&,U32){return 1u;});
    wrap("EnableWindow",[](Process&,const std::shared_ptr<Dialog>&,U32){return 0u;});
    for(const char* name:{"SetWindowPos","MoveWindow","UpdateWindow","InvalidateRect","SetForegroundWindow","IsWindowVisible","IsWindow","WINNLSEnableIME"}){
        try{wrap(name,[](Process&,const std::shared_ptr<Dialog>&,U32){return 1u;});}catch(const std::runtime_error&){}
    }
}
}
