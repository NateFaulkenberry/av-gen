#include "ui/claude_notice.hpp"

namespace avgen::ui::anthropic {

const std::vector<std::pair<std::string, std::string>>& sentText() {
    static const std::vector<std::pair<std::string, std::string>> kText{
        {"Leaves your Mac", "Your messages, notes and attached files, pictures of your scene, and any file Claude reads are sent to "
                            "Anthropic, under the terms of your Claude account."},
        {"What Anthropic may do with it",
         "On personal plans (Free, Pro, Max, Ultra), you choose whether Anthropic may use it to improve its models, at "
         "claude.ai/settings/data-privacy-controls. With that on, Anthropic keeps it for 5 years; with it off, for 30 days. On "
         "Team, Enterprise and Console accounts, Anthropic says it doesn't train its models with it unless your organization has "
         "chosen that, and normally keeps it for 30 days."},
        {"Kept on your Mac", "AV Gen saves each project's chat in the project's own folder, where it stays until you delete it. "
                             "Claude Code also keeps its own copy of the chats in Library/Application Support/avgen in your home folder."},
    };
    return kText;
}

const std::vector<std::pair<std::string, std::string>>& abilitiesText() {
    static const std::vector<std::pair<std::string, std::string>> kText{
        {"Folders it can read", "Your project and Documents/AV Gen, and Downloads for files to bring into the project. You can add or "
                                "remove folders in Settings > Claude > Readable folders. Passwords, keys and Claude's own sign-in folder "
                                "stay closed."},
        {"Changes it makes", "It edits the open project and writes 3D files into that project. It has no general file editing and no "
                             "Terminal. Undo works, but keep copies."},
        {"Scripts", "It writes and runs scripts in Blender and Houdini, closed off from your other files and the internet. If you have "
                    "Substance 3D Painter, it runs with fixed steps instead, without that wall."},
        {"The web", "It can search and read web pages, and download pictures, models and textures from them into your project. A page "
                    "can contain text that tries to mislead it, so check results and don't leave private files in the folders above."},
        {"Mistakes and allowance", "It makes mistakes, and it can work for a long time and use your allowance while you are away."},
    };
    return kText;
}

} // namespace avgen::ui::anthropic
