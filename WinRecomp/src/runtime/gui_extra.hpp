// GDI text/drawing and the remaining USER32 surface used by DirectDraw-era
// titles. Native objects stay behind tokens; guest text is converted from the
// guest ANSI code page (e.g. 932) to UTF-16 so the host's own code page never
// reinterprets it.
std::wstring guest_wide(Process& p,const std::string& s){
    if(s.empty())return {};
    const int n=MultiByteToWideChar(p.options.ansi_code_page,0,s.data(),int(s.size()),nullptr,0);
    std::wstring w(std::size_t(std::max(n,0)),L'\0');if(n>0)MultiByteToWideChar(p.options.ansi_code_page,0,s.data(),int(s.size()),w.data(),n);return w;
}
// Game text (glyph codes, TextOut strings) uses the text code page, which a
// translation may set apart from the ANSI code page used for paths.
std::wstring guest_text_wide(Process& p,const std::string& s){
    if(s.empty())return {};const UINT cp=text_code_page(p.options);
    const int n=MultiByteToWideChar(cp,0,s.data(),int(s.size()),nullptr,0);
    std::wstring w(std::size_t(std::max(n,0)),L'\0');if(n>0)MultiByteToWideChar(cp,0,s.data(),int(s.size()),w.data(),n);return w;
}
std::string guest_narrow(Process& p,const std::wstring& w){
    if(w.empty())return {};
    const int n=WideCharToMultiByte(p.options.ansi_code_page,0,w.data(),int(w.size()),nullptr,0,nullptr,nullptr);
    std::string s(std::size_t(std::max(n,0)),'\0');if(n>0)WideCharToMultiByte(p.options.ansi_code_page,0,w.data(),int(w.size()),s.data(),n,nullptr,nullptr);return s;
}
void Gui::install_extra(){
    auto user=[&](const char* name,unsigned count,std::function<U32(Args)> f,U32 bad=0){api("user32.dll",name,count,std::move(f),bad);};
    auto gdi=[&](const char* name,unsigned count,std::function<U32(Args)> f){api("gdi32.dll",name,count,std::move(f));};
    auto rect_in=[this](U32 at){RECT r{};auto b=read_bytes(p,at,16);std::memcpy(&r,b.data(),16);return r;};
    auto rect_out=[this](U32 at,const RECT& r){p.memory.copy_in(at,std::span(reinterpret_cast<const std::uint8_t*>(&r),16));};
    auto object=[this](U32 id)->HGDIOBJ{auto it=handles.find(id);if(it==handles.end() || (it->second.kind!=Kind::gdi && it->second.kind!=Kind::brush))throw InvalidHandle{6};return reinterpret_cast<HGDIOBJ>(it->second.native);};

    // ---- GDI device contexts and objects ---------------------------------
    gdi("CreateCompatibleDC",1,[this](Args a){HDC base=a[0]?dc(a[0]):nullptr;HDC d=CreateCompatibleDC(base);if(!d){p.set_error(GetLastError());return 0u;}return token(Kind::dc,reinterpret_cast<std::uintptr_t>(d),0,true,false);});
    gdi("DeleteDC",1,[this](Args a){auto d=get<HDC>(a[0],Kind::dc);const auto value=DeleteDC(d);if(value)handles.erase(a[0]);return native_bool(value);});
    gdi("GetDeviceCaps",2,[this](Args a){return U32(GetDeviceCaps(dc(a[0]),signed32(a[1])));});
    gdi("CreateFontA",14,[this](Args a){
        LOGFONTW f{};f.lfHeight=signed32(a[0]);f.lfWidth=signed32(a[1]);f.lfEscapement=signed32(a[2]);f.lfOrientation=signed32(a[3]);f.lfWeight=signed32(a[4]);
        f.lfItalic=BYTE(a[5]);f.lfUnderline=BYTE(a[6]);f.lfStrikeOut=BYTE(a[7]);f.lfCharSet=BYTE(a[8]);f.lfOutPrecision=BYTE(a[9]);f.lfClipPrecision=BYTE(a[10]);f.lfQuality=BYTE(a[11]);f.lfPitchAndFamily=BYTE(a[12]);
        if(a[13]){auto face=guest_wide(p,p.read_string(a[13],64));
            // A GBK translation renders with SimHei (as its loader patch does), GB2312 charset.
            if(text_code_page(p.options)==936){face=L"SimHei";f.lfCharSet=GB2312_CHARSET;}
            wcsncpy_s(f.lfFaceName,face.c_str(),_TRUNCATE);if(std::getenv("WINRECOMP_TRACE_GDI"))std::fwprintf(stderr,L"[gdi] CreateFontA face='%ls' charset=%u height=%d\n",face.c_str(),unsigned(f.lfCharSet),int(f.lfHeight));}
        HFONT font=CreateFontIndirectW(&f);if(!font){p.set_error(GetLastError());return 0u;}
        if(a[13])requested_faces[reinterpret_cast<std::uintptr_t>(font)]=p.read_string(a[13],64);
        return token(Kind::gdi,reinterpret_cast<std::uintptr_t>(font),0,true,false);});
    gdi("CreatePen",3,[this](Args a){HPEN pen=CreatePen(signed32(a[0]),signed32(a[1]),a[2]);if(!pen){p.set_error(GetLastError());return 0u;}return token(Kind::gdi,reinterpret_cast<std::uintptr_t>(pen),0,true,false);});
    gdi("DeleteObject",1,[this,object](Args a){auto it=handles.find(a[0]);if(it==handles.end())throw InvalidHandle{6};const auto value=DeleteObject(object(a[0]));if(value && it->second.owned)handles.erase(it);return native_bool(value);});
    gdi("SelectObject",2,[this,object](Args a){HGDIOBJ previous=SelectObject(dc(a[0]),object(a[1]));if(!previous || previous==HGDI_ERROR)return 0u;
        for(const auto& [id,h]:handles)if((h.kind==Kind::gdi || h.kind==Kind::brush) && h.native==reinterpret_cast<std::uintptr_t>(previous))return id;
        return token(Kind::gdi,reinterpret_cast<std::uintptr_t>(previous));});
    gdi("SetBkMode",2,[this](Args a){return U32(SetBkMode(dc(a[0]),signed32(a[1])));});
    gdi("MoveToEx",4,[this](Args a){POINT pt{};const auto value=MoveToEx(dc(a[0]),signed32(a[1]),signed32(a[2]),&pt);if(value && a[3]){p.memory.store(a[3],U32(pt.x),32);p.memory.store(a[3]+4,U32(pt.y),32);}return native_bool(value);});
    gdi("LineTo",3,[this](Args a){return native_bool(LineTo(dc(a[0]),signed32(a[1]),signed32(a[2])));});
    gdi("TextOutA",5,[this](Args a){std::string s(signed32(a[4])>0?std::size_t(a[4]):0u,'\0');if(!s.empty()){auto b=read_bytes(p,a[3],s.size());std::memcpy(s.data(),b.data(),s.size());}
        const auto w=guest_text_wide(p,s);return native_bool(TextOutW(dc(a[0]),signed32(a[1]),signed32(a[2]),w.c_str(),int(w.size())));});
    gdi("BitBlt",9,[this](Args a){HDC source=a[5]?dc(a[5]):nullptr;return native_bool(BitBlt(dc(a[0]),signed32(a[1]),signed32(a[2]),signed32(a[3]),signed32(a[4]),source,signed32(a[6]),signed32(a[7]),a[8]));});
    // ---- GDI text metrics and glyphs ---------------------------------------
    gdi("GetTextMetricsA",2,[this](Args a){TEXTMETRICA m{};static_assert(sizeof(m)==56);const auto value=GetTextMetricsA(dc(a[0]),&m);if(value)p.memory.copy_in(a[1],std::span(reinterpret_cast<const std::uint8_t*>(&m),56));return native_bool(value);});
    gdi("GetCharABCWidthsA",4,[this](Args a){
        if(a[2]<a[1] || a[2]-a[1]>=256)unsupported("GetCharABCWidthsA range");std::vector<ABC> abc(a[2]-a[1]+1);
        const auto value=GetCharABCWidthsA(dc(a[0]),a[1],a[2],abc.data());if(value)p.memory.copy_in(a[3],std::span(reinterpret_cast<const std::uint8_t*>(abc.data()),abc.size()*sizeof(ABC)));return native_bool(value);});
    gdi("GetTextFaceA",3,[this](Args a){wchar_t face[LF_FACESIZE]{};const int n=GetTextFaceW(dc(a[0]),LF_FACESIZE,face);if(!n)return 0u;
        // Windows reports a localized family name ("MS Gothic" on a non-Japanese
        // system for a font created as its Japanese name). If the face the guest
        // asked for genuinely exists on the host, report the guest spelling.
        if(auto it=requested_faces.find(reinterpret_cast<std::uintptr_t>(GetCurrentObject(dc(a[0]),OBJ_FONT)));it!=requested_faces.end()){
            LOGFONTW probe{};probe.lfCharSet=DEFAULT_CHARSET;const auto wanted=guest_wide(p,it->second);wcsncpy_s(probe.lfFaceName,wanted.c_str(),_TRUNCATE);bool found=false;
            EnumFontFamiliesExW(dc(a[0]),&probe,[](const LOGFONTW*,const TEXTMETRICW*,DWORD,LPARAM flag)->int{*reinterpret_cast<bool*>(flag)=true;return 0;},LPARAM(&found),0);
            if(found){const auto w=guest_wide(p,it->second);wcsncpy_s(face,w.c_str(),_TRUNCATE);}
        }if(std::getenv("WINRECOMP_TRACE_GDI"))std::fwprintf(stderr,L"[gdi] GetTextFace -> '%ls'\n",face);auto s=guest_narrow(p,std::wstring(face));
        if(!a[2])return U32(s.size()+1);if(!a[1])return 0u;if(s.size()>=a[1])s.resize(a[1]-1);std::vector<std::uint8_t> out(s.begin(),s.end());out.push_back(0);p.memory.copy_in(a[2],out);return U32(s.size());});
    gdi("GetGlyphOutlineA",7,[this](Args a){
        // The character is a guest code-page code (double-byte codes have the
        // lead byte in bits 8-15); convert it, then use the wide API.
        const U32 ch=a[1];std::string bytes;if(ch>0xff){bytes+=char(ch>>8);bytes+=char(ch&0xff);}else bytes+=char(ch);
        const auto w=guest_text_wide(p,bytes);if(w.size()!=1)unsupported("GetGlyphOutlineA character "+hex(ch)+" is not one code-page character");
        MAT2 mat{};if(a[6]){auto b=read_bytes(p,a[6],16);std::memcpy(&mat,b.data(),16);}
        GLYPHMETRICS gm{};static_assert(sizeof(gm)==20);
        std::vector<std::uint8_t> buffer(a[4]);
        const DWORD n=GetGlyphOutlineW(dc(a[0]),UINT(w[0]),a[2],&gm,a[4],a[4] && a[5]?buffer.data():nullptr,a[6]?&mat:nullptr);
        if(n!=GDI_ERROR){if(a[3])p.memory.copy_in(a[3],std::span(reinterpret_cast<const std::uint8_t*>(&gm),20));if(a[4] && a[5])p.memory.copy_in(a[5],buffer);}
        return U32(n);});
    gdi("AddFontResourceA",1,[this](Args a){std::filesystem::path path;try{path=guest_file_path(p,p.read_string(a[0],1024));}catch(const GuestFault&){return 0u;}return U32(AddFontResourceExW(path.c_str(),FR_PRIVATE,nullptr));});
    gdi("RemoveFontResourceA",1,[this](Args a){std::filesystem::path path;try{path=guest_file_path(p,p.read_string(a[0],1024));}catch(const GuestFault&){return 0u;}return U32(RemoveFontResourceExW(path.c_str(),FR_PRIVATE,nullptr));});

    // ---- USER32: rectangles ------------------------------------------------
    user("IsRectEmpty",1,[rect_in](Args a){const auto r=rect_in(a[0]);return U32(r.left>=r.right || r.top>=r.bottom);});
    user("OffsetRect",3,[rect_in,rect_out](Args a){auto r=rect_in(a[0]);OffsetRect(&r,signed32(a[1]),signed32(a[2]));rect_out(a[0],r);return 1u;});
    user("UnionRect",3,[rect_in,rect_out](Args a){RECT r{};const auto x=rect_in(a[1]),y=rect_in(a[2]);const auto value=UnionRect(&r,&x,&y);rect_out(a[0],r);return U32(value);});
    // ---- USER32: windows ---------------------------------------------------
    user("AdjustWindowRect",3,[this,rect_in,rect_out](Args a){auto r=rect_in(a[0]);const auto value=AdjustWindowRect(&r,a[1],a[2]!=0);if(value)rect_out(a[0],r);return native_bool(value);});
    user("MoveWindow",6,[this](Args a){return native_bool(MoveWindow(hwnd(a[0]),signed32(a[1]),signed32(a[2]),signed32(a[3]),signed32(a[4]),a[5]!=0));});
    user("IsIconic",1,[this](Args a){if(p.options.background && a[0]==bg_window)return 0u;return U32(IsIconic(hwnd(a[0])));});
    user("OpenIcon",1,[this](Args a){return native_bool(OpenIcon(hwnd(a[0])));});
    user("SetForegroundWindow",1,[this](Args a){if(p.options.background){hwnd(a[0]);return 1u;}return U32(SetForegroundWindow(hwnd(a[0])));});
    user("GetLastActivePopup",1,[this](Args a){return window_token(GetLastActivePopup(hwnd(a[0])));});
    user("GetParent",1,[this](Args a){return window_token(GetParent(hwnd(a[0])));});
    user("GetWindow",2,[this](Args a){return window_token(GetWindow(hwnd(a[0]),a[1]));});
    user("GetWindowPlacement",2,[this](Args a){WINDOWPLACEMENT w{};w.length=sizeof(w);static_assert(sizeof(w)==44);const auto value=GetWindowPlacement(hwnd(a[0]),&w);if(value)p.memory.copy_in(a[1],std::span(reinterpret_cast<const std::uint8_t*>(&w),44));return native_bool(value);});
    user("GetClassLongA",2,[this](Args a){const int n=signed32(a[1]);
        if(n==GCLP_HCURSOR)return token(Kind::cursor,std::uintptr_t(GetClassLongPtrA(hwnd(a[0]),GCLP_HCURSOR)));
        if(n==GCLP_HICON || n==GCLP_HICONSM)return token(Kind::icon,std::uintptr_t(GetClassLongPtrA(hwnd(a[0]),n)));if(n==GCL_STYLE || n==-8/*GCL_CBWNDEXTRA*/ || n==-20/*GCL_CBCLSEXTRA*/)return U32(GetClassLongA(hwnd(a[0]),n));unsupported("GetClassLongA index "+std::to_string(n));});
    user("GetWindowTextA",3,[this](Args a){wchar_t buffer[512]{};GetWindowTextW(hwnd(a[0]),buffer,512);auto s=guest_narrow(p,buffer);if(!a[2])return 0u;if(s.size()>=a[2])s.resize(a[2]-1);std::vector<std::uint8_t> out(s.begin(),s.end());out.push_back(0);p.memory.copy_in(a[1],out);return U32(s.size());});
    user("SetWindowTextA",2,[this](Args a){const auto w=guest_wide(p,a[1]?p.read_string(a[1],1024):std::string());return native_bool(SetWindowTextW(hwnd(a[0]),w.c_str()));});
    user("WaitMessage",0,[this](Args){return native_bool(WaitMessage());});
    user("SetTimer",4,[this](Args a){if(a[3])unsupported("SetTimer with a TIMERPROC callback");return U32(SetTimer(hwnd(a[0]),a[1],a[2],nullptr));});
    user("KillTimer",2,[this](Args a){return native_bool(KillTimer(hwnd(a[0]),a[1]));});
    user("GetKeyboardState",1,[this](Args a){if(p.options.virtual_input){p.memory.copy_in(a[0],std::span(vkeys.data(),256));return 1u;}BYTE keys[256]{};const auto value=GetKeyboardState(keys);if(value)p.memory.copy_in(a[0],std::span(keys,256));return native_bool(value);});
    user("WINNLSEnableIME",2,[](Args){return 1u;});
    user("SystemParametersInfoA",4,[this,rect_out](Args a){
        if(a[0]==SPI_GETWORKAREA){RECT r{};const auto value=SystemParametersInfoW(SPI_GETWORKAREA,0,&r,0);if(value)rect_out(a[2],r);return native_bool(value);}
        if(a[0]==0x0072/*SPI_GETSCREENSAVERRUNNING*/ || a[0]==0x0010/*SPI_GETSCREENSAVEACTIVE*/){if(a[2])p.memory.store(a[2],0,32);return 1u;}
        unsupported("SystemParametersInfoA action "+hex(a[0]));});
    user("MessageBoxA",4,[this](Args a){
        // Unattended runs must not block: log the box and take its default answer.
        const auto text=a[1]?p.read_string(a[1],4096):std::string(),caption=a[2]?p.read_string(a[2],512):std::string();
        const auto w=guest_wide(p,"["+caption+"] "+text);
        std::string utf8(std::size_t(WideCharToMultiByte(CP_UTF8,0,w.data(),int(w.size()),nullptr,0,nullptr,nullptr)),'\0');
        WideCharToMultiByte(CP_UTF8,0,w.data(),int(w.size()),utf8.data(),int(utf8.size()),nullptr,nullptr);
        std::fprintf(stderr,"[MessageBoxA] %s\n",utf8.c_str());const U32 kind=a[3]&0xfu;return kind==3 || kind==4?6u:1u;});
    // ---- USER32: popup menus are native menus built from the guest RT_MENU
    // template; item text crosses the boundary in the guest ANSI code page.
    auto menu=[this](U32 id){return get<HMENU>(id,Kind::menu);};
    user("LoadMenuA",2,[this](Args a){
        if(a[0] && a[0]!=p.image_base)unsupported("menus from arbitrary guest DLLs are not supported");
        ResourceName name;if(a[1]<0x10000)name=std::uint16_t(a[1]);else{std::u16string s;for(char c:p.read_string(a[1],256))s.push_back(char16_t(std::toupper(static_cast<unsigned char>(c))));name=s;}
        auto res=find_resource(p.source_image(),std::uint16_t(4),name,0x411);if(!res)res=find_resource(p.source_image(),std::uint16_t(4),name);
        if(!res){p.set_error(1814);return 0u;}
        auto bytes=resource_bytes(p.source_image(),*res);std::vector<std::uint8_t> copy(bytes.begin(),bytes.end());
        HMENU m=LoadMenuIndirectW(copy.data());if(!m){p.set_error(GetLastError());return 0u;}
        return token(Kind::menu,reinterpret_cast<std::uintptr_t>(m),0,true);});
    user("DestroyMenu",1,[this,menu](Args a){auto it=handles.find(a[0]);const auto value=DestroyMenu(menu(a[0]));if(value && it->second.owned){
        // Submenu tokens die with their parent.
        for(auto h=handles.begin();h!=handles.end();)if(h->second.kind==Kind::menu && !h->second.owned && !IsMenu(reinterpret_cast<HMENU>(h->second.native)))h=handles.erase(h);else ++h;
        handles.erase(a[0]);}return native_bool(value);});
    user("GetSubMenu",2,[this,menu](Args a){return token(Kind::menu,reinterpret_cast<std::uintptr_t>(GetSubMenu(menu(a[0]),signed32(a[1]))));});
    user("CheckMenuItem",3,[menu](Args a){return U32(CheckMenuItem(menu(a[0]),a[1],a[2]));});
    user("EnableMenuItem",3,[menu](Args a){return U32(EnableMenuItem(menu(a[0]),a[1],a[2]));});
    user("DeleteMenu",3,[this,menu](Args a){return native_bool(DeleteMenu(menu(a[0]),a[1],a[2]));});
    // MENUITEMINFOA (48 bytes): cbSize fMask fType fState wID hSubMenu hbmpChecked
    // hbmpUnchecked dwItemData dwTypeData cch hbmpItem. Bitmaps are not carried.
    user("GetMenuItemInfoA",4,[this,menu](Args a){
        auto f=[&](unsigned i){return p.memory.load(a[3]+4*i,32);};
        if(f(0)<44)unsupported("short MENUITEMINFOA");const U32 mask=f(1);
        MENUITEMINFOW mi{};mi.cbSize=sizeof mi;mi.fMask=mask&(MIIM_STATE|MIIM_ID|MIIM_SUBMENU|MIIM_DATA|MIIM_TYPE|MIIM_FTYPE|MIIM_STRING);
        wchar_t text[512]{};const bool want_text=(mask&(MIIM_TYPE|MIIM_STRING))!=0;if(want_text){mi.dwTypeData=text;mi.cch=511;}
        if(!GetMenuItemInfoW(menu(a[0]),a[1],a[2]!=0,&mi)){p.set_error(GetLastError());return 0u;}
        if(mask&(MIIM_TYPE|MIIM_FTYPE))p.memory.store(a[3]+8,mi.fType,32);
        if(mask&MIIM_STATE)p.memory.store(a[3]+12,mi.fState,32);
        if(mask&MIIM_ID)p.memory.store(a[3]+16,mi.wID,32);
        if(mask&MIIM_SUBMENU)p.memory.store(a[3]+20,token(Kind::menu,reinterpret_cast<std::uintptr_t>(mi.hSubMenu)),32);
        if(mask&MIIM_DATA)p.memory.store(a[3]+32,U32(mi.dwItemData),32);
        if(want_text && !(mi.fType&(MFT_BITMAP|MFT_SEPARATOR))){
            auto s=guest_narrow(p,std::wstring(text,mi.cch));const U32 out=f(9),cap=f(10);
            if(out && cap){if(s.size()>=cap)s.resize(cap-1);std::vector<std::uint8_t> v(s.begin(),s.end());v.push_back(0);p.memory.copy_in(out,v);}
            p.memory.store(a[3]+40,U32(s.size()),32);
        }
        return 1u;});
    user("SetMenuItemInfoA",4,[this,menu](Args a){
        auto f=[&](unsigned i){return p.memory.load(a[3]+4*i,32);};
        if(f(0)<44)unsupported("short MENUITEMINFOA");const U32 mask=f(1);
        if(mask&(MIIM_SUBMENU|MIIM_CHECKMARKS|MIIM_BITMAP))unsupported("SetMenuItemInfoA mask "+hex(mask));
        MENUITEMINFOW mi{};mi.cbSize=sizeof mi;mi.fMask=mask;mi.fType=f(2);mi.fState=f(3);mi.wID=f(4);mi.dwItemData=f(8);
        std::wstring text;if((mask&MIIM_STRING) || ((mask&MIIM_TYPE) && !(mi.fType&(MFT_BITMAP|MFT_SEPARATOR)))){text=f(9)?guest_wide(p,p.read_string(f(9),1024)):std::wstring();mi.dwTypeData=text.data();mi.cch=UINT(text.size());}
        return native_bool(SetMenuItemInfoW(menu(a[0]),a[1],a[2]!=0,&mi));});
    user("TrackPopupMenuEx",6,[this,menu](Args a){
        if(a[5])unsupported("TrackPopupMenuEx with TPMPARAMS");
        const auto h=hwnd(a[4]);SetForegroundWindow(h);
        const auto value=TrackPopupMenuEx(menu(a[0]),a[1],signed32(a[2]),signed32(a[3]),h,nullptr);
        PostMessageW(h,WM_NULL,0,0);return U32(value);});
    user("LoadAcceleratorsA",2,[](Args){return 0u;});
    user("TranslateAcceleratorA",3,[](Args){return 0u;});
}
