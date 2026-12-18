// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * first_run.cpp -- first run (first_run.h; docs/MENUS.md, "First run").
 *
 * Each screen is built into first_run.rml's #main and #hints; progress
 * updates only its own elements, so focus and hover survive. The setup
 * library's long jobs (the disc check, the downloads, the install) run on
 * one worker thread at a time and report through setup::Progress into Job,
 * which tick() reads.
 */
#include "first_run.h"

#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cstdlib>
#include <cstdio>
#include <functional>

#include "hdfury/setup/http.h"

#ifdef __ANDROID__
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace hdfury::ui {

/* ---- the worker's shared state ------------------------------------------- */

struct FirstRunScreen::Job {
    std::mutex m;
    std::string stage;
    uint64_t stage_total = 0, stage_done = 0, bytes_done = 0;
    std::vector<setup::UpdatePackage> list;   /* the downloads, in order */
    int current = -1;                          /* which of them is downloading */
    bool done = false;
    std::string error;                         /* empty: it worked */
    bool no_space = false;
    uint64_t need = 0, avail = 0;
    setup::DiscCheck disc;
    std::vector<fs::path> packages;
    uint64_t installed_bytes = 0;
    std::atomic<bool> cancel{false};
};

namespace {

using Job = FirstRunScreen::Job;

struct JobProgress final : setup::Progress {
    Job& j;
    explicit JobProgress(Job& job) : j(job) {}
    void stage(const std::string& what, uint64_t total) override
    {
        std::lock_guard<std::mutex> l(j.m);
        j.stage = what;
        j.stage_total = total;
        j.stage_done = 0;
    }
    void advance(uint64_t delta) override
    {
        std::lock_guard<std::mutex> l(j.m);
        j.stage_done += delta;
        j.bytes_done += delta;
    }
    bool cancelled() override { return j.cancel.load(); }
};

/* What the game adds on its first start: its own install of the disc's
 * archives (hdd0/game/BCES00664DATA, ~1.9 GB). Asked for up front. */
constexpr uint64_t kGameOwnInstall = 2100ull << 20;

fs::path from_utf8(const std::string& s) { return fs::path(std::u8string((const char8_t*)s.data(), s.size())); }
std::string to_utf8(const fs::path& p)
{
    const std::u8string u = p.u8string();
    return std::string((const char*)u.data(), u.size());
}

std::string esc(const std::string& s) { return Rml::StringUtilities::EncodeRml(s); }

/* The name to show for the picked file. Android's picker gives a content://
 * address, e.g. content://com.android.externalstorage.documents/document/
 * primary%3ADownload%2FWipEout.iso: its last part, decoded, after the last
 * '/' or ':'. */
std::string shown_name(const fs::path& p)
{
    const std::string s = to_utf8(p);
    if (s.rfind("content://", 0) != 0) return to_utf8(p.filename());
    std::string d;
    const std::string last = s.substr(s.find_last_of('/') + 1);
    for (size_t i = 0; i < last.size(); i++) {
        if (last[i] == '%' && i + 2 < last.size() && std::isxdigit((unsigned char)last[i + 1]) && std::isxdigit((unsigned char)last[i + 2])) {
            d += (char)std::strtol(last.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else {
            d += last[i];
        }
    }
    const size_t cut = d.find_last_of("/:");
    return cut == std::string::npos ? d : d.substr(cut + 1);
}

#ifdef __ANDROID__
/* The setup library's way to a content:// address (setup::set_uri_opener):
 * SDL asks Android's content resolver for a descriptor; the library gets its
 * own copy of it. */
int open_content_uri(const std::string& uri)
{
    SDL_IOStream* io = SDL_IOFromFile(uri.c_str(), "rb");
    if (!io) {
        std::fprintf(stderr, "[first-run] cannot open %s: %s\n", uri.c_str(), SDL_GetError());
        return -1;
    }
    const int fd = (int)SDL_GetNumberProperty(SDL_GetIOProperties(io), SDL_PROP_IOSTREAM_FILE_DESCRIPTOR_NUMBER, -1);
    const int mine = fd >= 0 ? dup(fd) : -1;
    SDL_CloseIO(io);
    return mine;
}
#endif

std::string size_text(uint64_t b)
{
    char t[32];
    if (b >= (1ull << 30)) std::snprintf(t, sizeof t, "%.1f GB", b / 1073741824.0);
    else std::snprintf(t, sizeof t, "%.1f MB", b / 1048576.0);
    return t;
}

uint64_t tree_bytes(const fs::path& p)
{
    std::error_code ec;
    if (fs::is_regular_file(p, ec)) return fs::file_size(p, ec);
    uint64_t n = 0;
    for (fs::recursive_directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec)) n += it->file_size(ec);
    return n;
}

std::string btn(const std::string& id, const std::string& label, const std::string& small = "")
{
    return "<div class=\"btn f\" id=\"" + id + "\"><span>" + esc(label) + "</span>" +
           (small.empty() ? "" : "<span class=\"small\">" + esc(small) + "</span>") + "</div>";
}

/* The bottom bar: hints for confirm and back (the controller's own labels
 * come from FocusList::refresh_hints). */
std::string hints(const std::string& left, const std::string& back, const std::string& confirm)
{
    std::string h = "<span class=\"left\">" + esc(left) + "</span>";
    if (!back.empty()) h += "<div class=\"hint\"><span class=\"glyph\" id=\"glyph-back\">B</span><span>" + esc(back) + "</span></div>";
    if (!confirm.empty()) h += "<div class=\"hint\"><span class=\"glyph\" id=\"glyph-confirm\">A</span><span>" + esc(confirm) + "</span></div>";
    return h;
}

std::string eyebrow(int n) { return "<div class=\"eyebrow\">FIRST RUN \xC2\xB7 " + std::to_string(n) + " OF 4</div>"; }

std::string message(const std::string& title, const std::string& text, const std::string& buttons)
{
    return "<div class=\"msg-icon\">!</div><div class=\"title\">" + esc(title) + "</div><div class=\"words\"><div class=\"lede\">" + esc(text) +
           "</div></div><div class=\"spacer\"/><div class=\"btnrow main wrap\">" + buttons + "</div>";
}

std::string step_row(int state, const std::string& label, const std::string& size = "")
{
    /* state: 0 to come, 1 now, 2 done */
    const char* mark = state == 2 ? "<span class=\"tick\"/>" : "<span class=\"dot\"/>";
    return std::string("<div class=\"step") + (state == 1 ? " now" : "") + "\"><span class=\"mark\">" + mark + "</span><span>" +
           esc(label) + "</span>" + (size.empty() ? "" : "<span class=\"sz\">" + esc(size) + "</span>") + "</div>";
}

/* ---- the system's pickers (they answer on any thread, any time) ---------- */

struct PickBox {
    std::mutex m;
    bool ready = false, failed = false;
    std::string path, error;
};
PickBox g_pick;

void SDLCALL on_pick(void*, const char* const* list, int)
{
    std::lock_guard<std::mutex> l(g_pick.m);
    g_pick.ready = true;
    g_pick.failed = list == nullptr;
    g_pick.error = list ? "" : SDL_GetError();
    g_pick.path = list && list[0] ? list[0] : "";
}

}  // namespace

/* -------------------------------------------------------------------------- */

FirstRunScreen::FirstRunScreen() = default;
FirstRunScreen::~FirstRunScreen() { close(); }

bool FirstRunScreen::open(Rml::Context* ctx, SDL_Window* window, const FirstRunContext& fc)
{
    ctx_ = ctx;
    window_ = window;
    fc_ = fc;
#ifdef __ANDROID__
    setup::set_uri_opener(open_content_uri);   /* the picker's content:// addresses */
#endif
    root_ = fs::path(fc.data_root).make_preferred();   /* shown: the platform's own separators */
    doc_ = ctx->LoadDocument("screens/first_run.rml");
    if (!doc_) return false;
    doc_->Show();
    find_candidates();
    show(Step::Welcome);
    return true;
}

void FirstRunScreen::close()
{
    if (job_) job_->cancel = true;
    if (worker_.joinable()) worker_.join();
    job_.reset();
    work_ = Work::None;
    nav.detach();
    if (doc_) doc_->Close();
    doc_ = nullptr;
}

/* Disc images where people keep them (Downloads, Documents, the desktop, the
 * home folder, next to the game), the ones that check out as this game:
 * offered on the welcome screen. On a handheld in a game mode the system's
 * file picker may not open at all; this way there is still a way on. */
void FirstRunScreen::find_candidates()
{
    std::vector<fs::path> dirs;
    for (SDL_Folder f : { SDL_FOLDER_DOWNLOADS, SDL_FOLDER_DOCUMENTS, SDL_FOLDER_DESKTOP, SDL_FOLDER_HOME })
        if (const char* d = SDL_GetUserFolder(f)) dirs.push_back(from_utf8(d));
    if (const char* b = SDL_GetBasePath()) dirs.push_back(from_utf8(b));
    if (!root_.empty()) dirs.push_back(root_);
    for (const fs::path& d : dirs) {
        std::error_code ec;
        for (fs::directory_iterator it(d, ec), end; !ec && it != end && candidates_.size() < 3; it.increment(ec)) {
            std::string ext = it->path().extension().string();
            for (char& ch : ext) ch = (char)std::tolower((unsigned char)ch);
            if (ext != ".iso" || !it->is_regular_file(ec) || it->file_size(ec) < (1ull << 30)) continue;
            if (std::find(candidates_.begin(), candidates_.end(), it->path()) != candidates_.end()) continue;
            if (setup::check_disc(it->path()).problem == setup::DiscProblem::None) candidates_.push_back(it->path());
        }
    }
}

/* ---- the screens ------------------------------------------------------------ */

void FirstRunScreen::show(Step s)
{
    step_ = s;
    modal_ = false;
    doc_->SetClass("modal", false);
    if (Rml::Element* m = doc_->GetElementById("modal")) m->SetInnerRML("");
    std::string main, bar;
    const std::string where = to_utf8(root_);
    switch (s) {
    case Step::Welcome: {
        main = eyebrow(1) + "<div class=\"title\">Set up WipEout HD Fury</div><div class=\"words\">"
               "<div class=\"lede\">This port runs your own copy of the game. You need the European disc (BCES00664) as a "
               "decrypted ISO image. The four official updates are downloaded for you.</div>"
               "<div class=\"note\">Nothing from the disc is sent anywhere. The game data goes in " + esc(where) + ".</div>";
        if (!note_.empty()) main += "<div class=\"note\">" + esc(note_) + "</div>";
        main += "</div><div class=\"spacer\"/><div class=\"btnrow main wrap\">" + btn("pick-disc", "Choose disc image");
        for (size_t i = 0; i < candidates_.size(); i++)
            main += btn("use-" + std::to_string(i), "Use " + to_utf8(candidates_[i].filename()), to_utf8(candidates_[i].parent_path()));
        if (fc_.desktop) main += btn("quit", "Quit");
        main += "</div>";
        bar = hints("Step 1: your disc image", "", "Select");
        break;
    }
    case Step::Checking:
        main = eyebrow(1) + "<div class=\"title\">Checking the disc image</div><div class=\"prog\"><div class=\"pbar\">"
               "<div class=\"pfill\" style=\"width: 35%;\"/></div><div class=\"figs\"><span class=\"l\">" +
               esc(shown_name(iso_)) + "</span><span>Reading the title</span></div></div>";
        bar = hints("", "", "");
        break;
    case Step::DiscBad: {
        std::string title, text;
        switch (disc_.problem) {
        case setup::DiscProblem::WrongGame:
            title = "That isn't WipEout HD Fury";
            text = "The image you chose is " + (disc_.title.empty() ? std::string("another game") : disc_.title) + " (" + disc_.title_id +
                   "). This port needs the European release of WipEout HD Fury, BCES00664.";
            break;
        case setup::DiscProblem::Encrypted:
            title = "This disc image is still encrypted";
            text = "It looks like a PS3 disc, but its files can't be read yet. Dump the disc again with a tool that writes a "
                   "decrypted ISO, or decrypt this one with its disc key, then choose it again.";
            break;
        case setup::DiscProblem::NotPs3Disc:
            title = "That isn't a PS3 disc image";
            text = "The file you chose isn't a PS3 game disc in ISO format. Choose the ISO image of your WipEout HD Fury disc.";
            break;
        default:
            title = "That file can't be read";
            text = "Check that it is still there and that you can open it, then try again. (" + disc_.detail + ")";
            break;
        }
        main = message(title, text, btn("pick-disc", "Choose another") + btn("to-welcome", "Back"));
        bar = hints("", "Back", "Select");
        break;
    }
    case Step::Updates:
        main = eyebrow(2) + "<div class=\"title\">Download the game's updates</div><div class=\"words\">"
               "<div class=\"lede\">The game needs Sony's four official updates, 02.10 to 02.51 (about 37 MB). They come straight "
               "from Sony's servers and are checked before they're installed.</div>"
               "<div class=\"note\">Already have the .pkg files? Choose the folder they're in instead.</div></div>"
               "<div class=\"spacer\"/><div class=\"btnrow main\">" + btn("download", "Download") + btn("pick-folder", "I have the files") + "</div>";
        bar = hints("Disc image OK: " + disc_.title_id + (disc_.version.empty() ? "" : ", version " + disc_.version), "Back", "Select");
        break;
    case Step::Downloading:
        main = eyebrow(2) + "<div class=\"title\">Downloading updates</div><div class=\"prog\"><div class=\"pbar\"><div class=\"pfill\" id=\"pfill\"/></div>"
               "<div class=\"figs\"><span class=\"l\" id=\"fig-l\">Asking Sony's server for the updates</span><span id=\"fig-r\"></span></div>"
               "<div class=\"steps\" id=\"steps\"></div></div>";
        bar = hints("", "Cancel", "");
        speed_ms_ = SDL_GetTicks();
        speed_bytes_ = 0;
        speed_ = 0;
        break;
    case Step::DownloadFailed:
        main = message("The download stopped", error_ + ". Updates already downloaded are kept. Check the connection and try again, or use .pkg files you already have.",
                       btn("download", "Try again") + btn("pick-folder", "I have the files") + btn("to-updates", "Back"));
        bar = hints("", "Back", "Select");
        break;
    case Step::FolderBad: {
        std::string list;
        for (size_t i = 0; i < missing_.size(); i++) list += (i ? (i + 1 == missing_.size() ? " and " : ", ") : "") + missing_[i];
        main = message("The updates aren't all there",
                       (missing_.size() == 4 ? std::string("That folder has none of the game's updates.")
                                             : "That folder is missing update" + std::string(missing_.size() > 1 ? "s " : " ") + list + ".") +
                           " All four are needed (02.10, 02.30, 02.50 and 02.51): each builds on the last.",
                       btn("pick-folder", "Choose another folder") + btn("download", "Download") + btn("to-updates", "Back"));
        bar = hints("", "Back", "Select");
        break;
    }
    case Step::Installing:
        main = eyebrow(3) + "<div class=\"title\">Installing</div><div class=\"prog\"><div class=\"pbar\"><div class=\"pfill\" id=\"pfill\"/></div>"
               "<div class=\"figs\"><span class=\"l\" id=\"fig-l\">Checking the updates</span><span id=\"fig-r\">0%</span></div>"
               "<div class=\"steps\" id=\"steps\"></div></div>";
        bar = hints("This takes a few minutes", "Stop", "");
        break;
    case Step::InstallFailed:
        main = message("The install didn't finish", error_ + ". Nothing half-finished was kept.",
                       btn("install", "Try again") + btn("to-welcome", "Start again"));
        bar = hints("", "Back", "Select");
        break;
    case Step::NoSpace:
        main = message("Not enough space",
                       "The game needs about " + size_text(need_) + " free in " + where + " (the disc copy, and what the game installs itself "
                       "on its first start). There is " + size_text(avail_) + ". Make some room, then try again.",
                       btn("install", "Try again") + btn("to-welcome", "Back"));
        bar = hints("", "Back", "Select");
        break;
    case Step::Done:
        main = "<div class=\"msg-icon ok\"><span class=\"tick\"/></div>" + eyebrow(4) + "<div class=\"title\">Ready to race</div><div class=\"facts\">"
               "<div class=\"fact\"><span class=\"k\">Game</span><span class=\"v\">WipEout HD Fury, Europe, version 02.51</span></div>"
               "<div class=\"fact\"><span class=\"k\">Game data</span><span class=\"v\">" + esc(where) + " (" + size_text(installed_bytes_) + ")</span></div>"
               "<div class=\"fact\"><span class=\"k\">Saves</span><span class=\"v\">" + esc(fc_.save_dir) + "</span></div></div>"
               "<div class=\"words\"><div class=\"note\">On its first start the game copies part of the disc to the drive (about 2 GB), so that start takes a "
               "little longer.</div></div>"
               "<div class=\"spacer\"/><div class=\"btnrow main\">" + btn("play", "Play") + btn("launcher", "Launcher") + "</div>";
        bar = hints("", "", "Select");
        break;
    }
    if (Rml::Element* e = doc_->GetElementById("main")) e->SetInnerRML(main);
    if (Rml::Element* e = doc_->GetElementById("hints")) e->SetInnerRML(bar);
    nav.attach(doc_);
    if (s == Step::Downloading || s == Step::Installing) update_progress();
}

/* "Stop installing?" over the install, which goes on meanwhile. */
void FirstRunScreen::show_modal(bool on)
{
    modal_ = on;
    doc_->SetClass("modal", on);
    Rml::Element* m = doc_->GetElementById("modal");
    if (!m) return;
    if (!on) {
        m->SetInnerRML("");
        /* the screen's own focusables back (it has none while installing) */
        nav.attach(doc_);
        return;
    }
    m->SetInnerRML("<div class=\"sheet\"><div class=\"sheet-title\">Stop installing?</div><div class=\"sheet-text\">Nothing half-finished is "
                   "kept. You can start again from the disc image.</div><div class=\"btnrow\">" +
                   btn("keep-installing", "Keep installing") + btn("stop-install", "Stop") + "</div></div>");
    nav.attach(doc_);
}

void FirstRunScreen::action(Action a)
{
    if (picking_ || a == Action::None) return;
    switch (a) {
    case Action::Up:
    case Action::Left: nav.move(-1); return;
    case Action::Down:
    case Action::Right: nav.move(1); return;
    case Action::Confirm: nav.activate(); return;
    case Action::Back: break;
    default: return;
    }
    if (modal_) { show_modal(false); return; }
    switch (step_) {
    case Step::DiscBad:
    case Step::Updates:
    case Step::InstallFailed:
    case Step::NoSpace: show(Step::Welcome); break;
    case Step::DownloadFailed:
    case Step::FolderBad: show(Step::Updates); break;
    case Step::Downloading: if (job_) job_->cancel = true; break;   /* finished() goes back to Updates */
    case Step::Installing: show_modal(true); break;
    default: break;
    }
}

void FirstRunScreen::picked(const std::string& id)
{
    if (id == "pick-disc") pick_disc();
    else if (id.rfind("use-", 0) == 0) {
        const size_t i = (size_t)std::atoi(id.c_str() + 4);
        if (i < candidates_.size()) { iso_ = candidates_[i]; start(Work::Check); }
    }
    else if (id == "quit") result_ = FirstRunResult::Quit;
    else if (id == "to-welcome") show(Step::Welcome);
    else if (id == "to-updates") show(Step::Updates);
    else if (id == "download") start(Work::Download);
    else if (id == "pick-folder") pick_folder();
    else if (id == "install") start(Work::Install);
    else if (id == "keep-installing") show_modal(false);
    else if (id == "stop-install") {
        if (job_) job_->cancel = true;   /* finished() goes back to the welcome screen */
        show_modal(false);
    }
    else if (id == "play") result_ = FirstRunResult::Play;
    else if (id == "launcher") result_ = FirstRunResult::Launcher;
}

void FirstRunScreen::pick_disc()
{
    static const SDL_DialogFileFilter filters[] = { { "Disc images (ISO)", "iso" }, { "All files", "*" } };
    { std::lock_guard<std::mutex> l(g_pick.m); g_pick.ready = false; }
    picking_ = true;
    SDL_ShowOpenFileDialog(on_pick, nullptr, window_, filters, 2, nullptr, false);
}

void FirstRunScreen::pick_folder()
{
    { std::lock_guard<std::mutex> l(g_pick.m); g_pick.ready = false; }
    picking_ = true;
    SDL_ShowOpenFolderDialog(on_pick, nullptr, window_, nullptr, false);
}

/* ---- the work ---------------------------------------------------------------- */

void FirstRunScreen::start(Work w)
{
    if (worker_.joinable()) worker_.join();
    job_ = std::make_shared<Job>();
    work_ = w;
    std::function<void(Job&, setup::Progress&)> fn;
    switch (w) {
    case Work::Check: {
        const fs::path iso = iso_;
        fn = [iso](Job& j, setup::Progress&) { j.disc = setup::check_disc(iso); };
        show(Step::Checking);
        break;
    }
    case Work::Download: {
        const fs::path dir = root_ / "updates";
        fn = [dir](Job& j, setup::Progress& p) {
            const auto http = setup::make_http();
            const std::vector<setup::UpdatePackage> all = setup::fetch_update_list(*http, p);
            std::vector<setup::UpdatePackage> want;
            for (const char* v : setup::kUpdateChain) {
                const auto it = std::find_if(all.begin(), all.end(), [&](const setup::UpdatePackage& u) { return u.version == v; });
                if (it == all.end()) throw setup::Error(std::string("Sony's update list has no ") + v);
                want.push_back(*it);
            }
            { std::lock_guard<std::mutex> l(j.m); j.list = want; }
            std::vector<fs::path> got;
            for (size_t i = 0; i < want.size(); i++) {
                { std::lock_guard<std::mutex> l(j.m); j.current = (int)i; j.stage.clear(); j.stage_done = 0; }
                got.push_back(setup::download_update(*http, want[i], dir, p));
            }
            std::lock_guard<std::mutex> l(j.m);
            j.packages = got;
            j.current = (int)want.size();
        };
        show(Step::Downloading);
        break;
    }
    case Work::Install: {
        setup::InstallOptions o;
        o.iso = iso_;
        o.updates = packages_;
        o.data_root = root_;
        const uint64_t disc_bytes = disc_.bytes;
        install_total_ = disc_bytes;
        for (const fs::path& p : packages_) { std::error_code ec; install_total_ += fs::file_size(p, ec); }
        fn = [o, disc_bytes](Job& j, setup::Progress& p) {
            std::error_code ec;
            fs::create_directories(o.data_root, ec);
            const fs::space_info sp = fs::space(o.data_root, ec);
            const uint64_t need = disc_bytes + kGameOwnInstall + (64ull << 20);
            if (!ec && sp.available < need) {
                std::lock_guard<std::mutex> l(j.m);
                j.no_space = true;
                j.need = need;
                j.avail = sp.available;
                return;
            }
            try {
                setup::install(o, p);
            } catch (...) {
                setup::remove_install(o.data_root);   /* nothing half-written that the game would use */
                throw;
            }
            const uint64_t n = tree_bytes(o.data_root / "extracted" / "disc") + tree_bytes(o.data_root / "hdd0" / "game" / setup::kTitleId) +
                               tree_bytes(o.data_root / "elf");
            std::lock_guard<std::mutex> l(j.m);
            j.installed_bytes = n;
        };
        show(Step::Installing);
        break;
    }
    case Work::None: return;
    }
    std::shared_ptr<Job> job = job_;
    worker_ = std::thread([job, fn] {
        JobProgress p(*job);
        std::string err;
        try {
            fn(*job, p);
        } catch (const std::exception& e) {
            err = e.what();
            if (err.empty()) err = "it stopped";
        }
        std::lock_guard<std::mutex> l(job->m);
        job->error = err;
        job->done = true;
    });
}

/* The worker is done: where it leads. */
void FirstRunScreen::finished()
{
    if (worker_.joinable()) worker_.join();
    const std::shared_ptr<Job> j = job_;
    const Work w = work_;
    work_ = Work::None;
    job_.reset();
    const bool cancelled = j->cancel.load();
    if (!j->error.empty() && !cancelled) {
        error_ = j->error;
        if (!error_.empty()) error_[0] = (char)std::toupper((unsigned char)error_[0]);
        std::fprintf(stderr, "[first-run] %s failed: %s\n", w == Work::Download ? "download" : w == Work::Install ? "install" : "check", j->error.c_str());
    }
    switch (w) {
    case Work::Check:
        disc_ = j->disc;
        std::fprintf(stderr, "[first-run] disc image %s: %s %s%s\n", to_utf8(iso_).c_str(), disc_.title_id.c_str(), disc_.version.c_str(),
                     disc_.detail.empty() ? "" : (" (" + disc_.detail + ")").c_str());
        if (disc_.problem != setup::DiscProblem::None) { show(Step::DiscBad); break; }
        /* updates already here (a second try, or downloaded before): straight on */
        if (const setup::UpdateScan s = setup::scan_updates(root_ / "updates"); s.missing.empty()) {
            packages_ = s.packages;
            start(Work::Install);
            break;
        }
        show(Step::Updates);
        break;
    case Work::Download:
        if (cancelled) show(Step::Updates);
        else if (!j->error.empty()) show(Step::DownloadFailed);
        else { packages_ = j->packages; start(Work::Install); }
        break;
    case Work::Install:
        if (cancelled) { note_ = "The install was stopped; nothing was kept."; show(Step::Welcome); note_.clear(); }
        else if (j->no_space) { need_ = j->need; avail_ = j->avail; show(Step::NoSpace); }
        else if (!j->error.empty()) show(Step::InstallFailed);
        else { installed_bytes_ = j->installed_bytes; std::fprintf(stderr, "[first-run] installed into %s\n", to_utf8(root_).c_str()); show(Step::Done); }
        break;
    case Work::None: break;
    }
}

void FirstRunScreen::update_progress()
{
    if (!job_) return;
    std::string stage;
    uint64_t done = 0, stage_done = 0;
    std::vector<setup::UpdatePackage> list;
    int current = -1;
    {
        std::lock_guard<std::mutex> l(job_->m);
        stage = job_->stage;
        done = job_->bytes_done;
        stage_done = job_->stage_done;
        list = job_->list;
        current = job_->current;
    }
    auto set = [&](const char* id, const std::string& rml) { if (Rml::Element* e = doc_->GetElementById(id)) e->SetInnerRML(rml); };
    auto fill = [&](double f) {
        if (Rml::Element* e = doc_->GetElementById("pfill")) e->SetProperty("width", std::to_string(std::min(100.0, f * 100.0)) + "%");
    };
    if (step_ == Step::Downloading) {
        if (list.empty()) return;
        uint64_t total = 0, got = 0;
        std::string rows;
        for (size_t i = 0; i < list.size(); i++) {
            total += list[i].size;
            if ((int)i < current) got += list[i].size;
            const int st = (int)i < current ? 2 : (int)i == current ? 1 : 0;
            rows += step_row(st, "Update " + list[i].version, size_text(list[i].size));
        }
        if (current >= 0 && current < (int)list.size()) got += std::min<uint64_t>(stage_done, list[current].size);
        fill(total ? (double)got / total : 0);
        /* speed over the last second or two, from the bytes that came down */
        const uint64_t now = SDL_GetTicks();
        if (now - speed_ms_ >= 1000) {
            const double s = (double)(done - speed_bytes_) / ((now - speed_ms_) / 1000.0);
            speed_ = speed_ > 0 ? speed_ * 0.5 + s * 0.5 : s;
            speed_ms_ = now;
            speed_bytes_ = done;
        }
        std::string right;
        if (speed_ > 1024) {
            char t[64];
            std::snprintf(t, sizeof t, "%.1f MB/s \xC2\xB7 about %d s left", speed_ / 1048576.0, (int)((total - got) / speed_) + 1);
            right = t;
        }
        set("fig-l", esc(size_text(got) + " of " + size_text(total)));
        set("fig-r", esc(right));
        set("steps", rows);
    } else if (step_ == Step::Installing) {
        /* the steps: the disc, each update, the executable */
        int at = 0;
        if (stage.rfind("Installing update ", 0) == 0) {
            const std::string v = stage.substr(18);
            for (int i = 0; i < 4; i++) if (v == setup::kUpdateChain[i]) at = 1 + i;
        } else if (stage.rfind("Decrypting", 0) == 0) at = 5;
        std::string rows = step_row(at == 0 ? 1 : 2, "Copying the disc", size_text(disc_.bytes));
        for (int i = 0; i < 4; i++) rows += step_row(at == 1 + i ? 1 : at > 1 + i ? 2 : 0, std::string("Installing update ") + setup::kUpdateChain[i]);
        rows += step_row(at == 5 ? 1 : 0, "Preparing the game's executable");
        const double f = install_total_ ? std::min(0.99, (double)done / install_total_) : 0;
        fill(f);
        set("fig-l", esc(stage.empty() ? "Checking the updates" : stage));
        set("fig-r", std::to_string((int)(f * 100)) + "%");
        set("steps", rows);
    }
}

void FirstRunScreen::tick()
{
    if (!doc_) return;
    /* the picker's answer */
    if (picking_) {
        std::unique_lock<std::mutex> l(g_pick.m);
        if (g_pick.ready) {
            g_pick.ready = false;
            picking_ = false;
            const bool failed = g_pick.failed;
            const std::string path = g_pick.path, err = g_pick.error;
            l.unlock();
            if (failed) {
                std::fprintf(stderr, "[first-run] the file picker failed: %s\n", err.c_str());
                note_ = "The system's file picker didn't open here (" + err + ")." +
                        (candidates_.empty() ? " Put the disc image in your Downloads folder and start the game again." : "");
                if (step_ == Step::Welcome || step_ == Step::DiscBad) show(Step::Welcome);
                else show(step_);
                note_.clear();
            } else if (!path.empty()) {
                if (step_ == Step::Welcome || step_ == Step::DiscBad) {
                    iso_ = from_utf8(path);
                    start(Work::Check);
                } else {
                    const setup::UpdateScan s = setup::scan_updates(from_utf8(path));
                    missing_ = s.missing;
                    if (s.missing.empty()) { packages_ = s.packages; start(Work::Install); }
                    else show(Step::FolderBad);
                }
            }
        }
    }
    if (job_) {
        bool done;
        { std::lock_guard<std::mutex> l(job_->m); done = job_->done; }
        if (done) finished();
        else update_progress();
    }
    if (!nav.picked.empty()) {
        const std::string id = nav.picked;
        nav.picked.clear();
        picked(id);
    }
}

}  // namespace hdfury::ui
