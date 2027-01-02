#pragma once

// The list of the open project's takes, drawn wherever the person looks for them: a card of Show setup, and over
// Perform from its Takes button. One implementation; what surrounds it is the caller's.

#include "ui/workspace/takes_logic.hpp"

#include <array>
#include <functional>
#include <string>

namespace avgen::ui::workspace {

struct TakesHost {
    // The takes of the open project. Rename and Delete are a person's; each returns why it was refused, or nothing.
    std::function<TakesView()> takes;
    std::function<std::string(const std::string& name, const std::string& to)> renameTake;
    std::function<std::string(const std::string& name)> trashTake;
    std::function<std::string(const std::string& name)> playTake;
    std::function<void(const std::string& name)> renderTake; // opens Render with the take chosen
};

class TakesList {
public:
    void draw(const TakesHost& host);
    void draw(const TakesHost& host, const TakesView& view); // the same, with the takes already read
    // Forgets a name being typed, a question being asked and the last refusal.
    void reset();

private:
    void drawName(const TakesHost& host, const TakeRow& row);
    void drawQuestion(const TakesHost& host);

    std::string renaming_;           // the take whose name is being typed
    std::array<char, 80> newName_{}; // as typed
    bool focusName_ = false;
    std::string trashing_;    // the take the person is being asked about
    std::string takeProblem_; // why the last press did not happen
};

} // namespace avgen::ui::workspace
