// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * folder_pick.cpp -- the system's folder picker, and on Android the way into
 * the folder it gives (folder_pick.h).
 */
#include "hdfury/ui/folder_pick.h"

#include <cstdio>
#include <cstdlib>
#include <mutex>

#ifdef __ANDROID__
#include <jni.h>
#endif

namespace hdfury::ui {

namespace {
struct Pick {
    std::mutex m;
    bool ready = false;
    std::string path, error;
} g_pick;

void answer(const char* path, const char* error)
{
    std::lock_guard<std::mutex> l(g_pick.m);
    g_pick.path = path ? path : "";
    g_pick.error = error ? error : "";
    g_pick.ready = true;
}

#ifndef __ANDROID__
void SDLCALL on_pick(void*, const char* const* list, int)
{
    if (!list) answer(nullptr, SDL_GetError());
    else answer(list[0], nullptr);
}
#endif

#ifdef __ANDROID__
/* The activity's class and its static methods, from any thread: SDL attaches
 * the thread, and the class comes from the activity itself (a thread made in
 * native code cannot FindClass the app's classes). */
struct Java {
    JNIEnv* env = nullptr;
    jclass cls = nullptr;
    explicit Java()
    {
        env = (JNIEnv*)SDL_GetAndroidJNIEnv();
        jobject act = env ? (jobject)SDL_GetAndroidActivity() : nullptr;
        if (act) {
            cls = env->GetObjectClass(act);
            env->DeleteLocalRef(act);
        }
    }
    ~Java() { if (cls) env->DeleteLocalRef(cls); }
    jmethodID method(const char* name, const char* sig) { return cls ? env->GetStaticMethodID(cls, name, sig) : nullptr; }
    bool failed()
    {
        if (!env->ExceptionCheck()) return false;
        env->ExceptionClear();
        return true;
    }
    std::string str(jstring s)
    {
        if (!s) return {};
        const char* c = env->GetStringUTFChars(s, nullptr);
        std::string r = c ? c : "";
        if (c) env->ReleaseStringUTFChars(s, c);
        env->DeleteLocalRef(s);
        return r;
    }
};
#endif
}  // namespace

void pick_folder(SDL_Window* window)
{
    {
        std::lock_guard<std::mutex> l(g_pick.m);
        g_pick.ready = false;
    }
#ifdef __ANDROID__
    (void)window;
    Java j;
    jmethodID m = j.method("pickFolder", "()V");
    if (!m) { answer(nullptr, "no folder picker"); return; }
    j.env->CallStaticVoidMethod(j.cls, m);
    if (j.failed()) answer(nullptr, "the folder picker failed");
#else
    SDL_ShowOpenFolderDialog(on_pick, nullptr, window, nullptr, false);
#endif
}

bool take_picked_folder(std::string* path, std::string* error)
{
    std::lock_guard<std::mutex> l(g_pick.m);
    if (!g_pick.ready) return false;
    g_pick.ready = false;
    if (path) *path = g_pick.path;
    if (error) *error = g_pick.error;
    return true;
}

#ifdef __ANDROID__
namespace android_tree {

bool usable(const std::string& tree)
{
    Java j;
    jmethodID m = j.method("treeUsable", "(Ljava/lang/String;)Z");
    if (!m) return false;
    jstring t = j.env->NewStringUTF(tree.c_str());
    const bool ok = j.env->CallStaticBooleanMethod(j.cls, m, t);
    j.env->DeleteLocalRef(t);
    return !j.failed() && ok;
}

std::string name(const std::string& tree)
{
    Java j;
    jmethodID m = j.method("treeName", "(Ljava/lang/String;)Ljava/lang/String;");
    if (!m) return tree;
    jstring t = j.env->NewStringUTF(tree.c_str());
    jstring r = (jstring)j.env->CallStaticObjectMethod(j.cls, m, t);
    j.env->DeleteLocalRef(t);
    if (j.failed()) return tree;
    return j.str(r);
}

bool list(const std::string& tree, std::vector<File>* out)
{
    out->clear();
    Java j;
    jmethodID m = j.method("treeList", "(Ljava/lang/String;)[Ljava/lang/String;");
    if (!m) return false;
    jstring t = j.env->NewStringUTF(tree.c_str());
    jobjectArray a = (jobjectArray)j.env->CallStaticObjectMethod(j.cls, m, t);
    j.env->DeleteLocalRef(t);
    if (j.failed() || !a) return false;
    const jsize n = j.env->GetArrayLength(a);
    for (jsize i = 0; i < n; i++) {
        const std::string line = j.str((jstring)j.env->GetObjectArrayElement(a, i));
        const size_t t1 = line.find('\t'), t2 = line.find('\t', t1 + 1);
        if (t1 == std::string::npos || t2 == std::string::npos) continue;
        File f;
        f.path = line.substr(0, t1);
        f.size = std::strtoull(line.substr(t1 + 1, t2 - t1 - 1).c_str(), nullptr, 10);
        f.modified_ms = std::strtoll(line.substr(t2 + 1).c_str(), nullptr, 10);
        out->push_back(f);
    }
    j.env->DeleteLocalRef(a);
    return true;
}

int open(const std::string& tree, const std::string& path, const char* mode)
{
    Java j;
    jmethodID m = j.method("treeOpen", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)I");
    if (!m) return -1;
    jstring t = j.env->NewStringUTF(tree.c_str()), p = j.env->NewStringUTF(path.c_str()), md = j.env->NewStringUTF(mode);
    const jint fd = j.env->CallStaticIntMethod(j.cls, m, t, p, md);
    j.env->DeleteLocalRef(t);
    j.env->DeleteLocalRef(p);
    j.env->DeleteLocalRef(md);
    return j.failed() ? -1 : fd;
}

}  // namespace android_tree
#endif

}  // namespace hdfury::ui

#ifdef __ANDROID__
/* HdfuryActivity.onFolderPicked: the picker's answer, on Android's UI thread. */
extern "C" JNIEXPORT void JNICALL Java_io_github_ikadmium_hdfury_HdfuryActivity_onFolderPicked(JNIEnv* env, jclass, jstring tree)
{
    if (!tree) {
        hdfury::ui::answer(nullptr, nullptr);
        return;
    }
    const char* c = env->GetStringUTFChars(tree, nullptr);
    hdfury::ui::answer(c, nullptr);
    env->ReleaseStringUTFChars(tree, c);
}
#endif
