// The wording and the modal for ADR-440. The state machine is in the header and has no ImGui in it.

#include "ui/unsaved_changes.hpp"

#include "ui/kit/layout.hpp"

#include <imgui.h>

#include <span>
#include <string>

namespace avgen::ui {

UnsavedAnswer drawUnsavedChangesModal(const UnsavedChangesGate& gate, const std::string& projectName,
                                      bool* answered) {
    if (answered != nullptr) {
        *answered = false;
    }
    if (!gate.prompting()) {
        return UnsavedAnswer::Cancel;
    }
    // ADR-3455: one question for the renders and the unsaved work. Once the renders are over and there is still work to
    // save, it is the ordinary question again.
    const bool renders = gate.aboutRenders() && (gate.renders().any() || !gate.dirty());
    const QuitWords quit = renders ? quitWords(gate.renders()) : QuitWords{"Save changes?", {}};
    const std::string subject = projectName.empty() ? std::string("This project") : "\u201c" + projectName + "\u201d";
    const std::string unsaved = subject + " has changes that are not saved.";
    UnsavedAnswer answer = UnsavedAnswer::Cancel;
    bool chose = false;
    // ADR-2663/3453: the shared pop-up. The close mark and Escape change nothing; Return presses the main button, which
    // is never one that loses work. Asked again every frame: the gate alone says whether the dialog is up.
    constexpr const char* kSlot = "unsaved-changes";
    if (kit::beginDialog(nullptr, kSlot, "Unsaved changes##avgen", true, 460.0f, quit.title)) {
        kit::beginDialogCard();
        if (renders) {
            kit::beginAnswer(gate.renders().any() ? kit::Answer::Says : kit::Answer::Good, quit.body);
            kit::endAnswer();
        }
        if (gate.dirty()) {
            kit::beginAnswer(kit::Answer::Asks, unsaved);
            kit::endAnswer();
        }
        kit::endDialogCard();
        using R = kit::ButtonRole;
        const auto press = [&](std::span<const kit::DialogButton> buttons, std::span<const UnsavedAnswer> answers) {
            if (const int i = kit::dialogFooter(buttons); i >= 0) {
                answer = answers[static_cast<std::size_t>(i)];
                chose = true;
            }
        };
        using A = UnsavedAnswer;
        if (!renders) {
            const kit::DialogButton b[] = {{"Don't save", R::Auxiliary}, {"Cancel", R::Cancel}, {"Save", R::Primary}};
            const A a[] = {A::Discard, A::Cancel, A::Save};
            press(b, a);
        } else if (!gate.renders().any()) {
            const kit::DialogButton b[] = {{"Cancel", R::Cancel}, {"Quit", R::Primary}};
            const A a[] = {A::Cancel, A::Discard};
            press(b, a);
        } else if (gate.dirty()) {
            const kit::DialogButton b[] = {{"Quit without saving", R::Auxiliary},
                                           {"Save and quit", R::Secondary},
                                           {"Keep rendering", R::Primary, session::Gate::ok(), true}};
            const A a[] = {A::Discard, A::Save, A::Cancel};
            press(b, a);
        } else {
            const kit::DialogButton b[] = {{"Quit", R::Auxiliary},
                                           {"Keep rendering", R::Primary, session::Gate::ok(), true}};
            const A a[] = {A::Discard, A::Cancel};
            press(b, a);
        }
        kit::endDialog(nullptr, kSlot, chose);
    }
    if (answered != nullptr) {
        *answered = chose;
    }
    return answer;
}

} // namespace avgen::ui
