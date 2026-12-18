// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * android_host.cpp -- what the game needs from Android before main() starts
 * its work (called first thing in main() on Android).
 *
 *   - Where things go. The rest of the port finds its folders through the
 *     XDG variables (data_paths.cpp, settings.cpp, the SPIR-V cache in
 *     main.cpp); an app process has neither those nor HOME, so they are set
 *     here from the app's own folders, unless already set:
 *       XDG_DATA_HOME   the app's external files folder: the data root
 *                       (.../files/hdfury-recomp) and, for now, the saves.
 *                       adb can reach it without root:
 *                       /sdcard/Android/data/io.github.ikadmium.hdfury/files
 *       XDG_CONFIG_HOME the app's internal files folder (settings.ini)
 *       XDG_CACHE_HOME  the app's cache folder (the SPIR-V cache)
 *   - Where the log goes. stdout and stderr go nowhere in an app, so both are
 *     piped into logcat (tag "hdfury") and into hdfury.log in the external
 *     files folder, replaced each start.
 */
#ifdef __ANDROID__
#include <SDL3/SDL.h>
#include <SDL3/SDL_system.h>

#include <android/log.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <string>

namespace {
int g_log_read = -1;
FILE* g_log_file = nullptr;

void* log_pump(void*)
{
    pthread_setname_np(pthread_self(), "logpump");
    char buf[4096];
    std::string line;
    for (;;) {
        const ssize_t n = read(g_log_read, buf, sizeof buf);
        if (n <= 0) break;
        if (g_log_file) { fwrite(buf, 1, (size_t)n, g_log_file); fflush(g_log_file); }
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\n') {
                __android_log_write(ANDROID_LOG_INFO, "hdfury", line.c_str());
                line.clear();
            } else {
                line += buf[i];
                if (line.size() >= 1000) {   /* logcat truncates long lines */
                    __android_log_write(ANDROID_LOG_INFO, "hdfury", line.c_str());
                    line.clear();
                }
            }
        }
    }
    return nullptr;
}

void set_default(const char* name, const char* value)
{
    if (value && *value && !getenv(name)) setenv(name, value, 1);
}
}  // namespace

void hdfury_android_init()
{
    const char* ext = SDL_GetAndroidExternalStoragePath();
    const char* internal = SDL_GetAndroidInternalStoragePath();
    const char* cache = SDL_GetAndroidCachePath();

    if (ext) g_log_file = fopen((std::string(ext) + "/hdfury.log").c_str(), "w");
    int fds[2];
    if (pipe(fds) == 0) {
        g_log_read = fds[0];
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[1]);
        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
        pthread_t t;
        if (pthread_create(&t, nullptr, log_pump, nullptr) == 0) pthread_detach(t);
    }

    /* env.txt in the external files folder: KEY=VALUE lines (# comments),
     * the developer switches a desktop run takes from its environment. */
    if (ext) {
        const std::string envf = std::string(ext) + "/env.txt";
        if (FILE* f = fopen(envf.c_str(), "r")) {
            char line[1024];
            while (fgets(line, sizeof line, f)) {
                size_t n = strcspn(line, "\r\n");
                line[n] = 0;
                char* eq = strchr(line, '=');
                if (line[0] == '#' || !eq || eq == line) continue;
                *eq = 0;
                setenv(line, eq + 1, 1);
                printf("[android] env.txt: %s=%s\n", line, eq + 1);
            }
            fclose(f);
        }
    }
    set_default("XDG_DATA_HOME", ext);
    set_default("XDG_CONFIG_HOME", internal);
    set_default("XDG_CACHE_HOME", cache);
    printf("[android] external %s, internal %s, cache %s\n",
           ext ? ext : "(none)", internal ? internal : "(none)", cache ? cache : "(none)");
}
#endif /* __ANDROID__ */
