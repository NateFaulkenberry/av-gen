# Installing AV Gen (pre-release)

For testers and developers. **macOS 26 or newer is required**, on a Mac with Apple silicon (M2 or newer), with 16 GB of
memory. AV Gen is pre-release software: it can be slow, crash or lose work, and it is not meant for
production.

## What you can choose

1. **AV Gen only.** The app. An assistant, and BlackHole 2ch, which lets AV Gen hear other apps, are optional extras.
   It asks for nothing else: no Homebrew, git, Blender, Houdini or developer tools.
2. **AV Gen and everything else.** Also the free 3D apps the assistant works with (Blender, Houdini Apprentice). Each
   one is explained first, and you can say no to any of them.

You can start with the first and add to it later. For either one you also choose the assistant that builds scenes from
your words: Claude, Gemini (new), both, or none. Everything you do by hand works without one.

## With a double-click

Download [AV-Gen-Installer.pkg](https://github.com/NateFaulkenberry/av-gen/releases/download/preview/AV-Gen-Installer.pkg),
double-click it and follow it. If that page is not there, no installer has been published yet: use Terminal, below.

- On the page with the choice, pick 1 or 2. Click a name to read more about it. macOS asks for an administrator's password.
- An assistant is set up in a Terminal window that opens by itself, because you read and accept what it can see first.
  With choice 2, the rest is guided there too.
- BlackHole is downloaded from its maker and checked, and then its own installer opens. It asks for a restart at the end.
- If AV Gen is already here, an older one is updated and a newer one is left alone. It offers to add other apps.
- It does not replace AV Gen while it is open. Save your work and quit it first.

## In Terminal

Open **Terminal** (press Cmd+Space, type `Terminal`, press Return) and paste:

```sh
curl -fsSL -o ~/Downloads/avgen-install.sh https://raw.githubusercontent.com/NateFaulkenberry/av-gen/main/install.sh && bash ~/Downloads/avgen-install.sh
```

It first asks which of the two you want. It explains each tool, asks before it installs anything, and can be stopped and run again: it carries on
from what is already there. It downloads a ready-built app, which takes a few minutes. Apple's developer tools,
Homebrew, git and CMake are only installed if you choose everything and then to build AV Gen from its code. To see every screen without changing anything, add ` --rehearse` at the end.

## With Claude Code

Start `claude` in Terminal and say:

> Install AV Gen for me. Download https://raw.githubusercontent.com/NateFaulkenberry/av-gen/main/install.sh
> to my Downloads folder, read it, then run it with `--agent` and guide me through it one question at a time.

### For Claude: how `--agent` works

The script does as much as it can, then stops with one line that says what it needs. Run it again after
each stop. It never waits for typing.

| It prints | Exit | Do this |
|---|---|---|
| `@@ASK name (choice)` | 10 | Explain it in plain words, ask the person, run the command it gives with their answer |
| `@@ASK setup`, `@@ASK assistant` | 10 | The two first choices. Say what each answer means, and don't choose for them |
| `@@ASK name (accept)` | 10 | Show the person **all** the text printed above it. Only their own yes counts. Never answer it for them |
| `@@ASK name (text)` | 10 | Ask for the value |
| `@@PERSON name` | 11 | Something only they can do: a password, a browser sign-in, another app's window. Give them the command for their own Terminal and wait until they say it is done |
| `@@WAIT name` | 12 | A long download or build is running by itself. Run the script again in a few minutes |
| `@@FAIL reason` | 1 | Explain it and help. Logs are in `~/.avgen-install/log` |
| `@@DONE` | 0 | Show the person the first-run steps, the first scene prompt and the tips |

Never ask for a password in the chat, never sign in for the person, and never accept a licence or a risk
for them. Do not get around a failed minimum requirement without their yes.

## Afterwards

| | |
|---|---|
| Start | open **AV Gen** in Applications, or `avgen` in Terminal (built it yourself: the icon on the Desktop) |
| Update | by itself (below), or `avgen update` |
| Go back to the version before | `avgen previous` |
| Add Blender, Houdini, BlackHole or an assistant | `avgen setup`, or run the installer again |
| Change the assistant | `avgen assistant` |
| Check | `avgen check` |
| First scene, sound, MIDI, playing live | `avgen guide` |
| Uninstall | `avgen uninstall`: a checklist of what is on this Mac; you choose what goes |

### Updates by themselves

The downloaded AV Gen looks for a newer version once a day, prepares it in the background and installs it **when you quit**. A notice says
when one is ready; *Restart to Update* does it at once and opens your project again. Nothing is downloaded or installed during a show or a
render, and a crash on stage brings back the same version.

- **What is sent:** a request to GitHub for the list of versions, and for the download. GitHub sees your internet address and the
  time, and the name "AVGen-Updater". Nothing about you, your Mac or your projects.
- **What is checked:** AV Gen's own update signature, and Apple's signature and check. A download that fails is thrown away.
- **Switch it off:** Settings > General > Updates. Help > Check for Updates still works, and asks before it downloads.
- **Where it works:** in Applications, for an account that may replace the app. It never asks for a password. If it can't update itself,
  Settings says why.

### Going back

The version you had is kept when a new one takes its place. If a new version stops twice while starting, AV Gen offers to go back. If it
can't even do that, type `avgen previous` in Terminal. The version you went back from is not installed again by itself; the next one is.

Going back changes no project. A project saved by a newer version says so before it opens: an older AV Gen can lose what it does
not know when it saves, so save a copy.

### Adding something later

`avgen setup` shows what is on this Mac and what is missing. You tick what you want, and only that is done. A new version
of AV Gen is on the list too, and so is "Go through everything again".

`avgen assistant` changes the assistant. An assistant you had stays on the Mac; `avgen uninstall` can remove it.

### Letting Claude do it

Start `claude` in Terminal and say:

> Run `avgen update`. If there is a new version, tell me in plain words what changed and ask me before you
> install it. Tell me when it is ready.

`avgen update` only ever installs a higher version than the one you have. Quit AV Gen first. The download is checked before it replaces anything, and if the new version does not start,
the one you had comes back.

If you build AV Gen yourself, the same command fetches the new code and rebuilds it. It never overwrites changes
you made to the code: it stops and says so. If a new version does not build, it prints the command that goes back.

### Uninstalling

`avgen uninstall` lists AV Gen and every tool it came with. What the installer added is ticked; what was on the
Mac before, Homebrew, Apple's tools and your projects are not. You change the ticks, and nothing happens before a
last yes. Folders go to the Trash. With Claude: "Run `avgen uninstall` and ask
me what to keep."

## What an assistant sends, and to whom

You read this before anything is installed or signed in, and nothing happens without your own yes. If you use two
assistants, you accept each one separately.

**Claude, from Anthropic.** Your messages, notes and attached files, pictures of your scene, and any file Claude reads are
sent to Anthropic, under the terms of your account. Claude can read the open project and `Documents/AV Gen`, `Downloads` for
files to bring into the project, and folders you add in Settings > Claude > Readable folders. It can search and read web pages,
and download pictures, models and textures from them into your project.

**Gemini, from Google (new).** It works through Antigravity CLI, Google's command-line tool, with your Google account.

- **Leaves your Mac:** your messages, notes and attached files, pictures of your scene, and any file Gemini reads are sent
  to Google, under its Antigravity terms, which you accept by using it: [antigravity.google/terms](https://antigravity.google/terms).
- **What Google may do with it:** on personal plans, free or paid, Google says it uses this to improve its products and
  AI, and that its staff and contractors may view it. On Workspace and Team plans, Google says it doesn't use it to train its
  AI unless that has been changed. Google keeps this until you ask it to delete it (its terms give
  antigravity-support@google.com for that). Google asks you not to submit anything confidential.
- **Turning that off:** run `agy` in Terminal, type `/config` and switch off Enable Telemetry. Google still uses your data to
  run the service, handle feedback and keep it safe. Google doesn't say whether people can still view it.
- **Folders it can read:** your project and `Documents/AV Gen`, and `Downloads` for files to bring into the project. You can
  add or remove folders in Settings > Gemini > Readable folders. Passwords, keys and sign-in folders stay closed.
- **Kept on your Mac:** Antigravity CLI keeps its own copy of the chats and pictures in `~/.gemini`.
- **Set up once:** after you agree and sign in, AV Gen starts Antigravity CLI once in an empty folder so that it can make its own
  files. No message is sent to Gemini.
- **New versions:** Antigravity CLI updates itself when you use it. If a new version has a setting AV Gen doesn't know, Gemini can
  be paused in AV Gen until it has been checked. Your chat stays.
- **Changes and scripts:** it edits the open project, and writes and runs scripts in Blender and Houdini, closed off from your
  other files and the internet. Substance 3D Painter runs with fixed steps instead, without that wall.
- **The web:** it can search the web, read public web pages, and download pictures, models and textures into your project.
  The address of a page it opens goes to that site. AV Gen fetches each page and shows its site in the chat.
- You must be 18 or older, in a country where Google offers it. A free account works. Personal plans have usage limits. A work
  or school account works only if its administrator has set Antigravity up.

## Good to know

- **macOS asks for the microphone** when AV Gen first listens. BlackHole and audio interfaces need that
  permission too. Without it the input is silent.
- **The download is signed and checked by Apple.** The installer checks the signature before it replaces anything.
  NDI output does not work in it.
- **A copy you build yourself** asks for the microphone in Terminal's name, because Terminal starts it, and a
  rebuild can make macOS ask again for folders such as the Desktop.
- **AV Gen has its own Claude sign-in** (Settings > Claude > Accounts), apart from the one in Terminal.
- **Adobe Substance 3D is optional and paid.** If Designer, Painter or Sampler is in Applications, the assistant can use
  it for richer materials. You don't need them, and a normal Creative Cloud plan does not include them. The
  installer explains this and can open Adobe's page; it never installs them.
- **Houdini Apprentice** is for non-commercial work only.
- **A self-built copy has two extras** the download leaves out: the denoiser for path-traced pictures and the
  Beat This! beat finder.
- **Projects in Finder.** A project is one item, `Name.avgen`, and a double click opens it once AV Gen is installed. For a
  self-built copy, run `tools/self_built_app.sh` in the AV Gen folder first, and again after each build. macOS then asks
  again for Documents and the microphone. With an Apple Developer ID certificate on your Mac, add `--sign`, and it asks once.
- **A company-managed Mac** may block Homebrew, new apps or audio drivers. Ask whoever manages it.
