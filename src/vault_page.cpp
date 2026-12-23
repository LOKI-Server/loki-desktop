#include "vault_page.hpp"

#include <wx/wx.h>
#include <wx/clipbrd.h>
#include <wx/filedlg.h>
#include <wx/filename.h>
#include <wx/listctrl.h>
#include <wx/srchctrl.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <thread>

#include "store.hpp"
#include "ui.hpp"
#include "vault_api.hpp"

namespace fs = std::filesystem;

namespace loki {
namespace {

wxString W(const std::string& text) { return wxString::FromUTF8(text); }
std::string U(const wxString& text) { return text.utf8_string(); }
using Alive = std::shared_ptr<std::atomic<bool>>;

struct Failure {
    std::string message, code;
    long status = 0;
};
/** Runs `job` on a worker thread, then `done` on the UI thread while `alive`. */
void run(Alive alive, std::function<void()> job, std::function<void(std::optional<Failure>)> done) {
    std::thread([alive, job = std::move(job), done = std::move(done)] {
        std::optional<Failure> failure;
        try { job(); }
        catch (const ApiError& e) { failure = Failure{e.what(), e.code, e.status}; }
        catch (const std::exception& e) { failure = Failure{e.what(), {}, 0}; }
        if (!*alive) return;
        wxTheApp->CallAfter([alive, done, failure] { if (*alive) done(failure); });
    }).detach();
}

/** Copies a secret, asking Windows to keep it out of clipboard history and cloud sync. */
bool copy_secret(const std::string& value) {
    if (!wxTheClipboard->Open()) return false;
    auto* data = new wxDataObjectComposite;
    data->Add(new wxTextDataObject(W(value)), true);
#ifdef __WXMSW__
    auto* exclude = new wxCustomDataObject(wxDataFormat("ExcludeClipboardContentFromMonitorProcessing"));
    exclude->SetData(1, "1");
    data->Add(exclude);
#endif
    const bool copied = wxTheClipboard->SetData(data);
    // Keep it available after the client closes, as with any other copy.
    if (copied) wxTheClipboard->Flush();
    wxTheClipboard->Close();
    return copied;
}

/** Text boxes use plain line breaks; that difference alone is not an edit. */
std::string plain_breaks(std::string text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\r') out += text[i];
        else if (i + 1 == text.size() || text[i + 1] != '\n') out += '\n';
    }
    return out;
}

/** Adds or edits one entry. It saves by itself and only closes once that worked. */
class EntryDialog : public wxDialog {
public:
    EntryDialog(wxWindow* parent, VaultApi api, VaultEntry entry)
        : wxDialog(parent, wxID_ANY, entry.id.empty() ? "Add to the key vault" : "Key vault entry", wxDefaultPosition,
                   wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
          api_(std::move(api)), work_(std::make_shared<Pending>()) {
        work_->entry = std::move(entry);
        auto* column = new wxBoxSizer(wxVERTICAL);
        const auto label = [&](const wxString& text) {
            column->Add(new wxStaticText(this, wxID_ANY, text), 0, wxBOTTOM, FromDIP(4));
        };
        label("Name");
        name_ = new wxTextCtrl(this, wxID_ANY, W(work_->entry.name));
        name_->SetHint("GitHub access token");
        column->Add(name_, 0, wxEXPAND | wxBOTTOM, FromDIP(12));
        label("Value");
        value_ = new wxTextCtrl(this, wxID_ANY, W(plain_breaks(work_->entry.value)), wxDefaultPosition, FromDIP(wxSize(-1, 130)),
                                wxTE_MULTILINE);
        auto font = value_->GetFont();
        font.SetFamily(wxFONTFAMILY_TELETYPE);
        value_->SetFont(font);
        column->Add(value_, 2, wxEXPAND | wxBOTTOM, FromDIP(12));

        label("Files");
        files_ = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(-1, 90)), wxLC_REPORT | wxLC_SINGLE_SEL);
        files_->AppendColumn("Name", wxLIST_FORMAT_LEFT, FromDIP(300));
        files_->AppendColumn("Size");
        ui::fill_last_column(files_);
        files_->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent&) { Update(); });
        files_->Bind(wxEVT_LIST_ITEM_DESELECTED, [this](wxListEvent&) { Update(); });
        column->Add(files_, 1, wxEXPAND);
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        attach_ = ui::button(this, row, wxS("Attach files…"), [this] { Attach(); });
        save_as_ = ui::button(this, row, wxS("Save as…"), [this] { SaveAs(); });
        remove_ = ui::button(this, row, "Remove", [this] { Remove(); });
        column->Add(row, 0, wxTOP, FromDIP(8));
        status_ = new ui::Status(this);
        column->Add(status_, 0, wxEXPAND | wxTOP, FromDIP(10));

        auto* outer = new wxBoxSizer(wxVERTICAL);
        outer->Add(column, 1, wxEXPAND | wxALL, FromDIP(16));
        outer->Add(CreateStdDialogButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(12));
        ok_ = static_cast<wxButton*>(FindWindow(wxID_OK));
        ok_->SetLabel(work_->entry.id.empty() ? "Add" : "Save");
        SetSizer(outer);
        SetMinSize(FromDIP(wxSize(440, 440)));
        SetSize(FromDIP(wxSize(580, 520)));
        CentreOnParent();
        Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { Save(); }, wxID_OK);
        // A save in progress decides how the dialog closes.
        Bind(wxEVT_BUTTON, [this](wxCommandEvent& e) { if (!busy_) e.Skip(); }, wxID_CANCEL);
        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& e) {
            if (busy_ && e.CanVeto()) e.Veto(); else e.Skip();
        });
        ShowFiles();
        name_->SetFocus();
    }
    ~EntryDialog() override { *alive_ = false; }
    /** Whether anything reached the server, even if the dialog was then cancelled. */
    bool Changed() const { return work_->changed; }

private:
    /** What is saved so far and what is still to do, so a failed save can be retried. */
    struct Pending {
        VaultEntry entry;
        std::vector<fs::path> attach;
        std::vector<VaultFile> remove;
        bool changed = false;
    };

    void Busy(const wxString& text) { busy_ = true; status_->Info(text); Update(); }
    void Update() {
        const auto row = Selected();
        for (wxWindow* w : {static_cast<wxWindow*>(name_), static_cast<wxWindow*>(value_), static_cast<wxWindow*>(files_),
                            static_cast<wxWindow*>(ok_), static_cast<wxWindow*>(attach_)}) w->Enable(!busy_);
        remove_->Enable(!busy_ && row >= 0);
        // Files that are not uploaded yet are still where they were picked.
        save_as_->Enable(!busy_ && row >= 0 && size_t(row) < work_->entry.files.size());
    }
    long Selected() const { return files_->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED); }
    void ShowFiles() {
        files_->DeleteAllItems();
        for (const auto& f : work_->entry.files) {
            const auto row = files_->InsertItem(files_->GetItemCount(), W(f.name));
            files_->SetItem(row, 1, wxFileName::GetHumanReadableSize(wxULongLong(f.size), "0 B", 1));
        }
        for (const auto& path : work_->attach) {
            const auto row = files_->InsertItem(files_->GetItemCount(), W(path_utf8(path.filename())));
            files_->SetItem(row, 1, "Added when you save");
        }
        Update();
    }
    void Attach() {
        wxFileDialog pick(this, "Attach files", "", "", "All files (*.*)|*.*", wxFD_OPEN | wxFD_FILE_MUST_EXIST | wxFD_MULTIPLE);
        if (pick.ShowModal() != wxID_OK) return;
        wxArrayString paths;
        pick.GetPaths(paths);
        for (const auto& text : paths) {
            const auto path = path_from_utf8(U(text));
            if (std::ranges::find(work_->attach, path) == work_->attach.end()) work_->attach.push_back(path);
        }
        ShowFiles();
    }
    void Remove() {
        const auto row = Selected();
        if (row < 0) return;
        const auto saved = work_->entry.files.size();
        if (size_t(row) < saved) {
            work_->remove.push_back(work_->entry.files[size_t(row)]);
            work_->entry.files.erase(work_->entry.files.begin() + row);
            status_->Info("The file is deleted when you save.");
        } else {
            work_->attach.erase(work_->attach.begin() + (row - long(saved)));
        }
        ShowFiles();
    }
    void SaveAs() {
        const auto row = Selected();
        if (row < 0 || size_t(row) >= work_->entry.files.size()) return;
        const auto file = work_->entry.files[size_t(row)];
        auto name = W(file.name);
        for (const auto* c : {"/", "\\", ":", "<", ">", "\"", "|", "?", "*"}) name.Replace(c, "_");
        wxFileDialog save(this, "Save file from the key vault", "", name, "All files (*.*)|*.*", wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
        if (save.ShowModal() != wxID_OK) return;
        const auto destination = path_from_utf8(U(save.GetPath()));
        Busy(wxS("Downloading…"));
        run(alive_, [api = api_, id = work_->entry.id, file, destination]() mutable { api.download(id, file.id, destination); },
            [this, name](std::optional<Failure> failure) {
                busy_ = false;
                if (failure) status_->Error(W(failure->message)); else status_->Success("Saved " + name + ".");
                Update();
            });
    }
    void Save() {
        if (busy_) return;
        const auto name = U(name_->GetValue().Strip(wxString::both)), value = U(value_->GetValue());
        if (name.empty()) { status_->Error("Enter a name."); name_->SetFocus(); return; }
        Busy(wxS("Saving…"));
        run(alive_, [api = api_, work = work_, name, value]() mutable {
            auto& entry = work->entry;
            if (entry.id.empty()) {
                entry.id = api.create(name, value);
            } else {
                std::optional<std::string> new_name, new_value;
                if (name != entry.name) new_name = name;
                if (value != plain_breaks(entry.value)) new_value = value;
                api.update(entry.id, new_name, new_value);
                if (new_value) entry.value = value;
            }
            entry.name = name;
            if (entry.value.empty()) entry.value = value;
            work->changed = true;
            while (!work->remove.empty()) {
                api.detach(entry.id, work->remove.back().id);
                work->remove.pop_back();
            }
            while (!work->attach.empty()) {
                api.attach(entry.id, work->attach.front());
                work->attach.erase(work->attach.begin());
            }
        }, [this](std::optional<Failure> failure) {
            busy_ = false;
            if (!failure) { EndModal(wxID_OK); return; }
            status_->Error(W(failure->message));
            ShowFiles();
        });
    }

    VaultApi api_;
    std::shared_ptr<Pending> work_;
    Alive alive_ = std::make_shared<std::atomic<bool>>(true);
    bool busy_ = false;
    wxTextCtrl *name_, *value_;
    wxListCtrl* files_;
    wxButton *attach_, *save_as_, *remove_, *ok_;
    ui::Status* status_;
};

class VaultPage : public wxPanel {
public:
    VaultPage(wxWindow* parent, Store& store) : wxPanel(parent), store_(store) {
        auto* contents = new wxBoxSizer(wxVERTICAL);
        auto header = ui::page_header(this, "Key vault", "Your passwords, access tokens and key files");
        refresh_ = ui::button(this, header.actions, "Refresh", [this] { Load(); });
        lock_ = ui::button(this, header.actions, "Lock", [this] {
            Guard([&] {
                Work(wxS("Locking…"), [api = Api()]() mutable { api.lock(); }, [this] { ForgetEntries(); SetLocked(true); });
            });
        });
        add_ = ui::button(this, header.actions, wxS("Add…"), [this] { Edit({}); });
        contents->Add(header.sizer, 0, wxEXPAND | wxBOTTOM, FromDIP(16));

        // Shown until the password has been entered once on this device.
        unlock_ = new wxPanel(this);
        auto* form = new wxBoxSizer(wxVERTICAL);
        form->Add(ui::paragraph(unlock_, wxS("Enter your LOKI password to open the key vault on this device. It stays open until you choose Lock or sign out.")),
                  0, wxEXPAND | wxBOTTOM, FromDIP(12));
        const auto field = [&](const wxString& label, long style) {
            form->Add(new wxStaticText(unlock_, wxID_ANY, label), 0, wxBOTTOM, FromDIP(4));
            auto* text = new wxTextCtrl(unlock_, wxID_ANY, "", wxDefaultPosition, FromDIP(wxSize(300, -1)), style | wxTE_PROCESS_ENTER);
            text->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { Unlock(); });
            form->Add(text, 0, wxBOTTOM, FromDIP(12));
            return text;
        };
        password_ = field("Password", wxTE_PASSWORD);
        code_ = field("Two-factor code, if your account uses one", 0);
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        unlock_button_ = ui::button(unlock_, row, "Unlock", [this] { Unlock(); });
        form->Add(row);
        unlock_->SetSizer(form);
        contents->Add(unlock_, 0, wxEXPAND);

        search_ = new wxSearchCtrl(this, wxID_ANY);
        search_->SetDescriptiveText("Search names and files");
        search_->ShowCancelButton(true);
        search_->Bind(wxEVT_TEXT, [this](wxCommandEvent&) { Fill(); });
        contents->Add(search_, 0, wxEXPAND | wxBOTTOM, FromDIP(10));

        list_ = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxLC_REPORT | wxLC_SINGLE_SEL);
        list_->AppendColumn("Name", wxLIST_FORMAT_LEFT, FromDIP(320));
        list_->AppendColumn("Updated", wxLIST_FORMAT_LEFT, FromDIP(140));
        list_->AppendColumn("Files", wxLIST_FORMAT_LEFT, FromDIP(200));
        ui::fill_last_column(list_);
        list_->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent&) { if (!filling_) UpdateControls(); });
        list_->Bind(wxEVT_LIST_ITEM_DESELECTED, [this](wxListEvent&) { if (!filling_) UpdateControls(); });
        // As on the other pages, never rebuild the list inside its own event.
        list_->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent&) {
            CallAfter([this, alive = alive_] { if (*alive) Open(); });
        });
        list_->Bind(wxEVT_LIST_KEY_DOWN, [this](wxListEvent& e) {
            if (e.GetKeyCode() == 'C' && wxGetKeyState(WXK_CONTROL)) Copy(); else e.Skip();
        });
        contents->Add(list_, 1, wxEXPAND);

        actions_ = new wxPanel(this);
        auto* buttons = new wxBoxSizer(wxHORIZONTAL);
        copy_ = ui::button(actions_, buttons, "Copy value", [this] { Copy(); });
        open_ = ui::button(actions_, buttons, wxS("Open…"), [this] { Open(); });
        delete_ = ui::button(actions_, buttons, wxS("Delete…"), [this] { Delete(); });
        actions_->SetSizer(buttons);
        contents->Add(actions_, 0, wxEXPAND | wxTOP, FromDIP(10));
        status_ = new ui::Status(this);
        contents->Add(status_, 0, wxEXPAND | wxTOP, FromDIP(10));
        auto* outer = new wxBoxSizer(wxVERTICAL);
        outer->Add(contents, 1, wxEXPAND | wxALL, FromDIP(24));
        SetSizer(outer);
        SetLocked(false);
    }
    ~VaultPage() override { *alive_ = false; }

    void Activate() {
        const auto token = store_.token();
        if (token != session_) {
            session_ = token;
            ForgetEntries();
            password_->Clear(); code_->Clear(); search_->ChangeValue("");
            SetLocked(false);
            status_->Clear();
        }
        // Other devices add entries too, so each visit reads the list again.
        if (!token.empty() && !locked_) Load();
    }

private:
    VaultApi Api() const { return VaultApi(store_.server(), session_); }

    /** Runs a request. Its result is dropped if the account changed meanwhile. */
    void Work(const wxString& doing, std::function<void()> job, std::function<void()> done) {
        if (busy_) return;
        busy_ = true;
        status_->Info(doing);
        UpdateControls();
        run(alive_, std::move(job), [this, token = session_, done = std::move(done)](std::optional<Failure> failure) {
            busy_ = false;
            if (token != session_) { if (!session_.empty()) Load(); return; }
            status_->Clear();
            if (!failure) done();
            else if (failure->code == "vault_locked") { ForgetEntries(); SetLocked(true); }
            else if (failure->status == 401) status_->Error(wxS("Your session has expired. Use Account → Reconnect to LOKI to sign in again."));
            else status_->Error(W(failure->message));
            UpdateControls();
        });
    }
    /** `Api()` refuses plain HTTP by throwing; show why instead. */
    template <class F> void Guard(F action) {
        try { action(); } catch (const std::exception& e) { status_->Error(W(e.what())); }
    }
    void Load(const wxString& after = {}) {
        Guard([&] {
            auto result = std::make_shared<std::vector<VaultEntry>>();
            Work(wxS("Loading…"), [api = Api(), result]() mutable { api.discover(); *result = api.entries(); }, [this, result, after] {
                entries_ = *result;
                SetLocked(false);
                Fill();
                if (!after.empty()) status_->Success(after);
                else if (entries_.empty()) status_->Info(wxS("Your vault is empty. Choose Add… to store a password, access token or key file."));
            });
        });
    }
    void Unlock() {
        const auto password = U(password_->GetValue()), code = U(code_->GetValue().Strip(wxString::both));
        if (password.empty()) { status_->Error("Enter your password."); return; }
        Guard([&] {
            Work(wxS("Unlocking…"), [api = Api(), password, code]() mutable { api.unlock(password, code); }, [this] {
                password_->Clear(); code_->Clear();
                Load();
            });
        });
    }
    void ForgetEntries() { entries_.clear(); shown_.clear(); list_->DeleteAllItems(); }
    void SetLocked(bool locked) {
        locked_ = locked;
        unlock_->Show(locked);
        for (wxWindow* w : {static_cast<wxWindow*>(search_), static_cast<wxWindow*>(list_), static_cast<wxWindow*>(actions_),
                            static_cast<wxWindow*>(refresh_), static_cast<wxWindow*>(lock_), static_cast<wxWindow*>(add_)}) w->Show(!locked);
        UpdateControls();
        Layout();
        if (locked && IsShownOnScreen()) password_->SetFocus();
    }
    void Fill() {
        const auto selected = Selected() ? Selected()->id : std::string();
        const auto query = search_->GetValue().Strip(wxString::both).Lower();
        filling_ = true;
        shown_.clear();
        list_->DeleteAllItems();
        for (const auto& entry : entries_) {
            wxString files;
            for (const auto& f : entry.files) files += (files.empty() ? "" : ", ") + W(f.name);
            if (!(W(entry.name) + " " + files).Lower().Contains(query)) continue;
            const auto row = list_->InsertItem(list_->GetItemCount(), W(entry.name));
            list_->SetItem(row, 1, wxDateTime(time_t(entry.updated)).Format("%Y-%m-%d %H:%M"));
            list_->SetItem(row, 2, files);
            shown_.push_back(entry);
            if (entry.id == selected) list_->SetItemState(row, wxLIST_STATE_SELECTED, wxLIST_STATE_SELECTED);
        }
        // A search that finds one entry is ready to copy.
        if (shown_.size() == 1 && !query.empty()) list_->SetItemState(0, wxLIST_STATE_SELECTED, wxLIST_STATE_SELECTED);
        filling_ = false;
        UpdateControls();
    }
    const VaultEntry* Selected() const {
        const auto row = list_->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
        return row >= 0 && size_t(row) < shown_.size() ? &shown_[size_t(row)] : nullptr;
    }
    void UpdateControls() {
        const bool entry = !busy_ && Selected();
        copy_->Enable(entry); open_->Enable(entry); delete_->Enable(entry);
        refresh_->Enable(!busy_); lock_->Enable(!busy_); add_->Enable(!busy_);
        unlock_button_->Enable(!busy_);
    }
    void Copy() {
        const auto* entry = Selected();
        if (!entry) return;
        Guard([&] {
            auto result = std::make_shared<VaultEntry>();
            Work(wxS("Copying…"), [api = Api(), id = entry->id, result]() mutable { *result = api.entry(id); }, [this, result] {
                if (result->value.empty()) status_->Info("This entry has no value to copy.");
                else if (copy_secret(result->value)) status_->Success("Copied the value of " + W(result->name) + ".");
                else status_->Error("Another program is using the clipboard. Try again.");
            });
        });
    }
    void Open() {
        const auto* entry = Selected();
        if (!entry || busy_) return;
        Guard([&] {
            auto result = std::make_shared<VaultEntry>();
            Work(wxS("Opening…"), [api = Api(), id = entry->id, result]() mutable { *result = api.entry(id); }, [this, result] {
                // Leave this callback before the dialog runs its own event loop.
                CallAfter([this, alive = alive_, result] { if (*alive) Edit(*result); });
            });
        });
    }
    void Edit(const VaultEntry& entry) {
        Guard([&] {
            const auto alive = alive_;
            bool changed = false, saved = false;
            {
                EntryDialog dialog(this, Api(), entry);
                saved = dialog.ShowModal() == wxID_OK;
                changed = dialog.Changed();
            }
            if (*alive && changed) Load(saved ? "Saved to your key vault." : "");
        });
    }
    void Delete() {
        const auto* entry = Selected();
        if (!entry) return;
        const auto id = entry->id;
        wxMessageDialog ask(this, "Its value and any attached files are deleted for good.", "Delete " + W(entry->name) + "?",
                            wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
        ask.SetYesNoLabels("Delete", "Cancel");
        if (ask.ShowModal() != wxID_YES) return;
        Guard([&] {
            Work(wxS("Deleting…"), [api = Api(), id]() mutable { api.remove(id); }, [this] { Load("Entry deleted."); });
        });
    }

    Store& store_;
    Alive alive_ = std::make_shared<std::atomic<bool>>(true);
    std::string session_;
    bool busy_ = false, locked_ = false, filling_ = false;
    std::vector<VaultEntry> entries_, shown_;
    wxPanel *unlock_, *actions_;
    wxTextCtrl *password_, *code_;
    wxSearchCtrl* search_;
    wxListCtrl* list_;
    wxButton *refresh_, *lock_, *add_, *unlock_button_, *copy_, *open_, *delete_;
    ui::Status* status_;
};
}  // namespace

wxPanel* build_vault_page(wxWindow* parent, Store& store) { return new VaultPage(parent, store); }
void activate_vault_page(wxPanel* page) { static_cast<VaultPage*>(page)->Activate(); }
}  // namespace loki
