// JNI bridge for the lower-screen companion (com.winrecomp.farthest.Companion).
#include "winrecomp/companion.hpp"
#include <jni.h>
#include <string>
extern "C" {
// Returns "serial\ttext" entries newer than `after` (oldest first).
JNIEXPORT jobjectArray JNICALL Java_com_winrecomp_farthest_Companion_nativeLines(JNIEnv* env,jclass,jlong after){
    const auto lines=wr::companion_lines_after(std::uint64_t(after<0?0:after),300);
    jobjectArray out=env->NewObjectArray(jsize(lines.size()),env->FindClass("java/lang/String"),nullptr);
    for(std::size_t i=0;i<lines.size();++i){
        const std::string s=std::to_string(lines[i].serial)+"\t"+lines[i].text;
        jstring js=env->NewStringUTF(s.c_str());env->SetObjectArrayElement(out,jsize(i),js);env->DeleteLocalRef(js);
    }
    return out;
}
JNIEXPORT jint JNICALL Java_com_winrecomp_farthest_Companion_nativeTakeTabRequests(JNIEnv*,jclass){return jint(wr::companion_take_tab_requests());}
JNIEXPORT void JNICALL Java_com_winrecomp_farthest_Companion_nativeAction(JNIEnv*,jclass,jint action){wr::companion_post(int(action));}
}
