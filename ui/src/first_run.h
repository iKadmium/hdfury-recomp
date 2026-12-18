// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * first_run.h -- first run (docs/MENUS.md, "First run"): shown when no game
 * data is found. The player chooses their disc image (the system's file
 * picker), the updates are downloaded (or a folder of them chosen), and the
 * setup library (setup/) installs it all into the data root, on a worker
 * thread, with progress. Steps: welcome, disc check, updates, install, done.
 */
#pragma once
#include <RmlUi/Core.h>
#include <SDL3/SDL.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "hdfury/setup/install.h"
#include "hdfury/setup/updates.h"
#include "rml_host.h"

namespace hdfury::ui {

struct FirstRunContext {
    std::string data_root;   /* where the game data goes */
    std::string save_dir;    /* shown when it is done */
    bool desktop = true;     /* Quit button (Android leaves through the system) */
};

enum class FirstRunResult { None, Play, Launcher, Quit };

class FirstRunScreen {
public:
    FirstRunScreen();
    ~FirstRunScreen();

    bool open(Rml::Context* ctx, SDL_Window* window, const FirstRunContext& fc);
    /* Stops whatever is running and waits for it; a stopped install is
     * removed (setup::remove_install). */
    void close();
    bool is_open() const { return doc_ != nullptr; }

    void action(Action a);
    void tick();   /* each frame: the worker's progress, the picker's answer, a picked button */
    FirstRunResult result() const { return result_; }

    FocusList nav;

    /* The worker's shared state (first_run.cpp). */
    struct Job;

private:
    enum class Step { Welcome, Checking, DiscBad, Updates, Downloading, DownloadFailed, FolderBad,
                      Installing, InstallFailed, NoSpace, Done };
    enum class Work { None, Check, Download, Install };

    void show(Step s);
    void show_modal(bool on);
    void picked(const std::string& id);
    void pick_disc();
    void pick_folder();
    void start(Work w);
    void finished();
    void update_progress();
    void find_candidates();

    Rml::Context* ctx_ = nullptr;
    Rml::ElementDocument* doc_ = nullptr;
    SDL_Window* window_ = nullptr;
    FirstRunContext fc_;
    Step step_ = Step::Welcome;
    bool modal_ = false;
    FirstRunResult result_ = FirstRunResult::None;

    std::filesystem::path root_, iso_;
    setup::DiscCheck disc_;
    std::vector<std::filesystem::path> packages_;
    std::vector<std::string> missing_;
    std::vector<std::filesystem::path> candidates_;   /* disc images found in the usual folders */
    std::string note_, error_;
    uint64_t installed_bytes_ = 0, install_total_ = 0, need_ = 0, avail_ = 0;

    Work work_ = Work::None;
    std::shared_ptr<Job> job_;
    std::thread worker_;
    bool picking_ = false;

    /* the download's speed: (ms, bytes) a second or two back */
    uint64_t speed_ms_ = 0, speed_bytes_ = 0;
    double speed_ = 0;
};

}  // namespace hdfury::ui
