# Installing AV Gen (pre-release)

For testers and developers. **macOS 26 or newer is required**, on a Mac with Apple silicon (M2 or newer), with 16 GB of
memory. AV Gen is pre-release software: it can be slow, crash or lose work, and it is not meant for
production.

## In Terminal

Open **Terminal** (press Cmd+Space, type `Terminal`, press Return) and paste:

```sh
curl -fsSL -o ~/Downloads/avgen-install.sh https://raw.githubusercontent.com/NateFaulkenberry/av-gen/main/install.sh && bash ~/Downloads/avgen-install.sh
```

It explains each tool, asks before it installs anything, and can be stopped and run again: it carries on
from what is already there. It downloads a ready-built app, which takes a few minutes. Apple's developer tools,
Homebrew, git and CMake are only installed if you choose to build AV Gen from its code. To see every screen without changing anything, add ` --rehearse` at the end.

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
| Update | `avgen update` |
| Check | `avgen check` |
| First scene, sound, MIDI, playing live | `avgen guide` |
| Uninstall | `avgen uninstall`: a checklist of what is on this Mac; you choose what goes |

### Letting Claude keep it up to date

Start `claude` in Terminal and say:

> Run `avgen update`. If there is a new version, tell me in plain words what changed and ask me before you
> install it. Tell me when it is ready.

Quit AV Gen first. The download is checked before it replaces anything, and if the new version does not start,
the one you had comes back.

If you build AV Gen yourself, the same command fetches the new code and rebuilds it. It never overwrites changes
you made to the code: it stops and says so. If a new version does not build, it prints the command that goes back.

### Uninstalling

`avgen uninstall` lists AV Gen and every tool it came with. What the installer added is ticked; what was on the
Mac before, Homebrew, Apple's tools and your projects are not. You change the ticks, and nothing happens before a
last yes. Folders go to the Trash. With Claude: "Run `avgen uninstall` and ask
me what to keep."

## Good to know

- **macOS asks for the microphone** when AV Gen first listens. BlackHole and audio interfaces need that
  permission too. Without it the input is silent.
- **The download is signed and checked by Apple.** The installer checks the signature before it replaces anything.
  NDI output does not work in it.
- **A copy you build yourself** asks for the microphone in Terminal's name, because Terminal starts it, and a
  rebuild can make macOS ask again for folders such as the Desktop.
- **AV Gen has its own Claude sign-in** (Settings > Claude > Accounts), apart from the one in Terminal.
- **Claude in AV Gen can read** the open project and `Documents/AV Gen`. You can add folders in Settings >
  Claude > Readable folders. What it reads is sent to Anthropic.
- **Adobe Substance 3D is optional and paid.** If Designer, Painter or Sampler is in Applications, Claude can use
  it for richer materials. You don't need them, and a normal Creative Cloud plan does not include them. The
  installer explains this and can open Adobe's page; it never installs them.
- **Houdini Apprentice** is for non-commercial work only.
- **A self-built copy has two extras** the download leaves out: the denoiser for path-traced pictures and the
  Beat This! beat finder.
- **A company-managed Mac** may block Homebrew, new apps or audio drivers. Ask whoever manages it.
