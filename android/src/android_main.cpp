// NativeActivity entry: runs the recompiled game on the activity's native
// thread with the portable GUI, software DirectDraw and the Android host.
// Game files live in the app's external files directory
// (/sdcard/Android/data/<package>/files): Farthest2015.exe, HD/, CD/, res/,
// optional fonts/msgothic.ttc. Saves go to WinRecompUser/ there, the runtime
// log to winrecomp.log. The Chinese-patch build (FARTHEST_CHS) runs
// Farthest2015_chs.exe and reads the patch's chs/ folder; fonts/simhei.ttf
// is optional (else the system CJK font's Simplified Chinese face).
#include "platform_android.hpp"
#include "winrecomp/process.hpp"
#include <android/log.h>
#include <android_native_app_glue.h>
#include <sys/stat.h>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <unistd.h>
#include <string>
#include <vector>
bool compiled_step(wr::Cpu&,wr::Memory&,std::uint64_t&);
namespace {
// stderr -> logcat (tag WinRecomp) and the log file: the external-storage file alone can lose output.
void forward_stderr(const std::string& path){
    int fds[2];if(pipe(fds)!=0)return;dup2(fds[1],2);close(fds[1]);setvbuf(stderr,nullptr,_IOLBF,0);
    std::thread([fd=fds[0],path]{
        std::FILE* file=std::fopen(path.c_str(),"w");std::string line;char buf[4096];
        for(ssize_t n;(n=read(fd,buf,sizeof buf))>0;){
            for(ssize_t i=0;i<n;++i){if(buf[i]==10){__android_log_write(ANDROID_LOG_INFO,"WinRecomp",line.c_str());if(file){std::fputs(line.c_str(),file);std::fputc(10,file);std::fflush(file);}line.clear();}else line.push_back(buf[i]);}
        }
    }).detach();
}
#ifdef FARTHEST_CHS
// Chinese-patch build: the original image with the patch's four byte changes, plus its chs/ folder.
constexpr const char* IMAGE_NAME="Farthest2015_chs.exe";
constexpr const char* IMAGE_SHA256="b596009ef89f3c9584701c055cf4b6608f1e00ac6c1a7963b846bd36cec83896";
#else
constexpr const char* IMAGE_NAME="Farthest2015.exe";
constexpr const char* IMAGE_SHA256="efb7ec8e00338376d37822880e7fb73ae86eca03895bf55a6b6826b1dda6a37f";
#endif
bool exists(const std::string& p){struct stat st{};return ::stat(p.c_str(),&st)==0;}
void wait_for_window(android_app* app){
    while(!app->window && !app->destroyRequested){
        int events=0;android_poll_source* source=nullptr;
        if(ALooper_pollOnce(100,nullptr,&events,reinterpret_cast<void**>(&source))>=0 && source)source->process(app,source);
    }
}
}
void android_main(android_app* app){
    const std::string data=app->activity->externalDataPath?app->activity->externalDataPath:"/sdcard/Android/data/com.winrecomp.farthest/files";
    forward_stderr(data+"/winrecomp.log");
    // Optional environment for diagnostics, KEY=VALUE per line, from <data>/env.txt (e.g. WINRECOMP_TRACE_AUDIO=1).
    if(std::FILE* f=std::fopen((data+"/env.txt").c_str(),"r")){char line[512];while(std::fgets(line,sizeof line,f)){std::string v(line);while(!v.empty() && (v.back()==10 || v.back()==13 || v.back()==32))v.pop_back();
        if(const auto eq=v.find('=');eq!=std::string::npos && eq>0)setenv(v.substr(0,eq).c_str(),v.substr(eq+1).c_str(),1);}std::fclose(f);}
    __android_log_print(ANDROID_LOG_INFO,"WinRecomp","data directory: %s",data.c_str());
    if(!exists(data+"/"+IMAGE_NAME) || !exists(data+"/HD")){
        if(std::FILE* f=std::fopen((data+"/PUT_GAME_FILES_HERE.txt").c_str(),"w")){
            std::fprintf(f,"Copy %s and the HD, CD and res folders of the game into this folder.\n"
                           "Optional: fonts/msgothic.ttc for the original Japanese font.\n",IMAGE_NAME);std::fclose(f);}
        __android_log_print(ANDROID_LOG_ERROR,"WinRecomp","game files missing in %s",data.c_str());
        ANativeActivity_finish(app->activity);
        while(!app->destroyRequested){int e;android_poll_source* s;if(ALooper_pollOnce(-1,nullptr,&e,reinterpret_cast<void**>(&s))>=0 && s)s->process(app,s);}
        return;
    }
    wr::set_platform_host(wr::make_android_host(app,data));
    wait_for_window(app);
    std::vector<std::string> args{"farthest",data+"/"+IMAGE_NAME,"--root",data,"--allow-write","--ansi-cp","932","--soft-ddraw","--portable-gui",
                                  "--dialog-skip","170","--text-hook","0x420f10:0x51dd48","--budget","9000000000000000000","--report",data+"/report.json"};
#ifdef FARTHEST_CHS
    args.insert(args.end()-4,{"--text-cp","936","--file-overlay","chs","--file-overlay","chs/cd","--crc-bypass","0x4a7be0","--png-overlay","0x4afac0:chs/pics"});
#endif
    // Optional extra options, one per line, from <data>/args.txt (debugging: --trace-api, ...).
    if(std::FILE* f=std::fopen((data+"/args.txt").c_str(),"r")){char line[512];while(std::fgets(line,sizeof line,f)){std::string v(line);while(!v.empty() && (v.back()==10 || v.back()==13 || v.back()==32))v.pop_back();if(!v.empty())args.insert(args.end()-2,v);}std::fclose(f);}
    std::vector<char*> argv;for(auto& a:args)argv.push_back(a.data());
    const int rc=wr::run_program(int(argv.size()),argv.data(),compiled_step,IMAGE_SHA256);
    __android_log_print(ANDROID_LOG_INFO,"WinRecomp","game exited with %d",rc);
    std::fflush(stderr);
    wr::set_platform_host(nullptr);
    ANativeActivity_finish(app->activity);
    while(!app->destroyRequested){int e;android_poll_source* s;if(ALooper_pollOnce(-1,nullptr,&e,reinterpret_cast<void**>(&s))>=0 && s)s->process(app,s);}
}
