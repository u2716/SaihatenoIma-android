#pragma once
#include "winrecomp/core.hpp"
#include "winrecomp/compiled.hpp"
#include "winrecomp/gui.hpp"
#include "winrecomp/directdraw.hpp"
#include <functional>
#include <memory>
#include <deque>
#include <filesystem>
namespace wr {
using StepFunction=bool(*)(Cpu&,Memory&,std::uint64_t&);
struct ProcessOptions {
    U32 stack_base{0x07000000},stack_size{0x00100000},teb{0x7ffde000};
    std::uint64_t instruction_budget{10000000};
    std::filesystem::path data_root{"."};
    std::string command_line{"program.exe"},image_name{"program.exe"};
    bool allow_file_write{false};
    std::string user_name{"WinRecomp"};
    U32 ansi_code_page{1252};
    bool software_ddraw{false};
    std::vector<U32> skipped_dialogs;   // --dialog-skip <id>: DialogBoxParam returns IDCANCEL without running the procedure
    U32 text_hook_pc{},text_hook_buffer{};   // --text-hook pc:buffer  page-of-text observer for the companion display
    bool portable_gui{false};    // --portable-gui: emulated USER32/GDI (the Android path) instead of native windows
    U32 text_code_page{};          // --text-cp: code page of game text (glyphs, DBCS lead bytes); 0 = ansi_code_page
    std::vector<std::string> file_overlays;   // --file-overlay dir: a file with the same name there replaces the requested one
    U32 png_overlay_pc{};std::string png_overlay_dir;   // --png-overlay pc:dir: name_<djb2 hex>.png there replaces the PNG read through pc
    std::vector<U32> crc_bypass;   // --crc-bypass pc: the routine at pc returns 0 and stores 0 to [esi]
    bool trace_api{false};std::vector<std::string> trace_api_filter;   // --trace-api-filter a,b: only names containing one of these       // --trace-api: log every API call (name, arguments, result) to stderr
    bool background{false};      // --background: never activate or show the window in front; the guest always sees itself active
    bool virtual_input{false};   // --virtual-input: polled input follows delivered messages  // --soft-ddraw: portable guest-memory DirectDraw   // CP_ACP; 932 for Shift-JIS titles
};
inline unsigned text_code_page(const ProcessOptions& o){return o.text_code_page?o.text_code_page:o.ansi_code_page;}
class Process {
public:
    struct Api { std::string dll,name;unsigned arguments{};bool caller_cleans_stack{};std::function<U32(Process&)> function; };
    struct Transfer { U32 pc{},return_address{};std::string api;std::vector<U32> arguments;std::string detail; };
private:
    std::unique_ptr<struct Win32State> win32_;
    std::unique_ptr<GuiBackend> gui_;
    std::unique_ptr<DirectDrawBackend> directdraw_;
    std::unique_ptr<Image> source_image_;
    std::map<U32,Api> apis_;
    std::map<std::string,U32> api_names_;
    std::map<std::string,U32> modules_;
    std::map<std::string,std::function<U32(Process&)>> data_imports_;
    bool redirected_{};
    U32 next_thunk_{0xf0000000},next_module_{0xe0000000};
    U32 arena_{},arena_left_{};std::vector<U32> arena_chunks_;   // small internal allocations
    StepFunction step_{};
    bool loaded_{},exited_{};
    U32 exit_code_{};

public:
    Cpu cpu;
    Memory memory;
    ProcessOptions options;
    U32 image_base{},image_size{},entry{},last_error{};
    std::string input_sha256;
    std::uint64_t budget{},executed_instructions{},api_calls{};
    std::deque<Transfer> recent_transfers;
    explicit Process(StepFunction step,ProcessOptions opts={});
    ~Process();
    Process(const Process&)=delete;Process& operator=(const Process&)=delete;
    void load(const Image& image);

    void register_api(const std::string& dll,const std::string& name,unsigned arguments,std::function<U32(Process&)> fn,bool caller_cleans_stack=false);
    U32 resolve(const std::string& dll,const std::string& name,bool allow_unimplemented=false);
    // Replaces a registered handler; the wrapper receives the previous one.
    void wrap_api(const std::string& dll,const std::string& name,std::function<U32(Process&,const std::function<U32(Process&)>&)> fn);
    // Data exports (e.g. msvcr90!_acmdln): the IAT slot receives the guest
    // address returned by the provider when the image is loaded.
    void register_data(const std::string& dll,const std::string& name,std::function<U32(Process&)> provider);
    // An API handler that sets the full guest context itself (longjmp, exit
    // paths) calls this; dispatch then skips its return/stack-cleanup epilogue.
    void redirect(){redirected_=true;}
    U32 module(const std::string& dll,bool create=false);
    std::string module_name(U32 handle) const;
    bool dispatch_api();
    U32 argument(unsigned index);
    U32 callback(U32 address,std::span<const U32> args,bool stdcall=true);
    U32 run();
    void exit(U32 code){exited_=true;exit_code_=code;}
    bool exited() const{return exited_;}
    U32 virtual_alloc(U32 address,U32 size,U32 allocation,U32 protection);
    bool virtual_free(U32 address,U32 size,U32 operation);
    bool virtual_protect(U32 address,U32 size,U32 protection,U32 old_protection);
    U32 allocate_bytes(std::size_t size,unsigned permission=Memory::Read|Memory::Write);
    // Returns an allocate_bytes block; small (arena) blocks are kept until exit.
    void release_bytes(U32 address);
    U32 allocate_small(std::size_t size);
    std::string read_string(U32 address,std::size_t maximum=32768);
    std::u16string read_wstring(U32 address,std::size_t maximum=32768);
    U32 put_string(const std::string& string);
    U32 put_wstring(const std::u16string& string);
    void set_error(U32 value);
    Win32State& state();
    const Image& source_image() const;
    GuiBackend* gui() {return gui_.get();}
    const DirectDrawBackend* directdraw() const {return directdraw_.get();}
    const GuiBackend* gui() const {return gui_.get();}
    std::string report() const;
};
void install_win32(Process& process);
void install_crt(Process& process);
void install_libpng(Process& process);
void install_dshow(Process& process);
void install_vdialog(Process& process);
void install_vorbisfile(Process& process);
void install_threads(Process& process);
void install_companion(Process& process);
// Guest CRT heap and setjmp/longjmp, shared with other runtime shims.
U32 guest_heap_alloc(Process& process,U32 size);
void guest_heap_free(Process& process,U32 address);
void guest_longjmp(Process& process,U32 jump_buffer,U32 value);
// Maps a guest path (relative, or under C:WinRecomp) into the data root.
std::filesystem::path guest_file_path(Process& process,const std::string& name);
int run_program(int argc,char** argv,StepFunction step,const char* expected_sha256);
}
