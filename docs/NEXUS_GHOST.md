# Nexus Ghost for NexusOS

Ghost opens inside Aurora. It helps with the guest desktop, project files and screen questions. Windows runs the model connection and displays the approval prompts. It never gives the guest a general network connection, a shared host directory or an API credential.

## Start in a clean desktop

1. Extract the Windows kit to a local folder. You need Python 3.11 or newer with Tk, QEMU for Windows in C:\Program Files\qemu, 2 GiB of guest memory and space for a 160 MiB desktop template (1 GiB for the private Chrome build).
2. **Start Ghost with Groq.cmd** opens the API key page with Groq selected. Keep the suggested model to use GPT-OSS 120B for chat and files, and Qwen 3.8 27B for screen requests. For local use or a different provider open **Start Nexus Ghost.cmd** and choose **Ghost settings**.
3. For an external model, select **API key** and choose OpenAI, OpenRouter, Gemini or Groq. Enter an available chat model ID and the matching key. Use a model that accepts images for screen questions and Guide. **Test connection** sends one short test question to that provider and shows the time to the complete response. **Use API model** applies the setting for the current launcher process. Requests may cost money. For Groq, either GPT-OSS option selects Qwen for image requests. If you enter a different model ID, Ghost uses it for both kinds of input. The in-guest assistant shows the actual model in each approval dialog. In Live, right-click the bar and select the shield to check the destination and sharing limits before Run. If a key has appeared in a chat, replace it in the provider console and enter its replacement only in the launcher.
4. For local use, choose **Local**. The default uses Ollama on this PC with llama3.2:3b for text and llama3.2-vision:11b for pictures. The kit includes no weights and performs no downloads. **Off** disconnects the model bridge. Direct desktop shortcuts still work.
5. Choose **Demo** to create a new desktop, then **Launch desktop**. Earlier Fork desktops retain their original kernel and apps. To move a lesson, export its selected files and import them as a new desktop. The [Fork guide](NEXUS_FORK.md) covers checkpoints, imports and sharing.
6. Press **Ctrl+Shift+Space** in Aurora or select **Nexus Ghost** in Launchpad. You can also select a project file and click **Ask Ghost** in Nexus Fork.

## Ghost Live

Select a new **Demo**, then **Ghost Live**. Focus the NexusOS window to see **Control computer** near the top. Click the text to type, then press **Enter** or click the arrow to send. Click the microphone to speak. Wait for **Talk or type** and the four sound bars before speaking. The white stop button cancels recording. Clicking the words during recording switches to typing.

Try **Open Task Manager** or **task manager kholo**. Both open Activity Monitor in NexusOS. The mic uses the installed Windows offline recognizer for one phrase, up to eight seconds. It starts only on request. A complete request to open one supported app runs directly as soon as speech recognition finishes. Partial words never trigger an action. Other results appear as an editable draft. Check it before pressing **Enter**. Voice recognition stays on the PC. Sending a draft follows your chosen model settings.

In a new **Demo** with the private Chrome build, say **open Chrome** or **Chrome kholo**. Ghost uses the desktop's Ctrl+Alt+C shortcut. The browser runs inside the offline NexusOS guest with a separate profile. Existing lightweight desktops do not include the browser. To build the private version from locally cached packages, pass `--with-chrome` to `nexus_fork_kit.py`. Keep this build for local use.

Drag the bar to move it. Right-click it or use the **…** menu in the expanded field for speed, spoken replies, privacy, docking, minimize and close. Click the minimized bar to reopen it. **Esc** dismisses the options or an empty editor. The tinted bar respects high contrast and disabled transparency at startup.

**Ctrl+Shift+J** focuses the bar or stops a task if Windows can register the shortcut. Click **Stop** or press **Esc** with the bar focused to cancel. Moving the pointer inside the active VM during a task can stop the remaining steps. A short action may finish first. Closing the bar ends Live for that boot. Shut down inside NexusOS to return to the launcher.

- Ask for **workspace 2**, **notes kholo**, **show all windows** or **open calculator then snap left**. Whole matching requests of up to five app and navigation steps run locally with no screen capture and no second prompt. Wait for a slow window to open before arranging it. Use **Normal** if the default **Fast** timing misses input. This changes keyboard and pointer timing only.
- Built-in launches on a fresh desktop use Super+Alt with F for Files, N for Notes, C for Calculator, P for Paint, I for Settings, H for Help, M for Monitor, K for Calendar, T for Terminal, A for About or O for Photos. These keys are reserved for direct requests. Earlier desktops lack the new app shortcuts.
- Try **Terminal kaha hai** for a temporary ring, **click Terminal** for a reviewed click or **Ask what is on screen** for a streaming answer. Turn on **Read aloud** to hear a reply.
- Use **Steer** to replace the current task with a new one. A goal edited in a preview returns to the bar as a draft. Clicks, changes to text, saves and model-generated actions require a separate visual review. **Apply + next** allows another step. **Stop** cannot undo an applied step or recall an upload.

Each **Run** or **Steer** authorizes up to five still frames of this guest over 30 seconds including review time. In API mode the named provider can receive the goal, full frames, recognized labels, and preceding action descriptions. Live does not include earlier chat or file attachments. Visible private information can be in a frame. Close sensitive content before Run. For individual upload review, use **Launch desktop** and the regular Ghost window. The Live bar neither captures the Windows desktop nor sends Windows keyboard or pointer events.

## Try a task

| What you want | How to do it |
| --- | --- |
| Start an app | Enter “notes kholo”, “open calculator” or “study mode”. Check the suggested action, then click the button. Study mode opens Files, Notes and Terminal in the guest. |
| Make a note | Enter “note likho: Call Ravi at 5” and confirm **Create note**. Ghost creates a new text file under Documents/Notes without replacing an existing file. |
| Edit a file | Select the project file in Fork, choose **Ask Ghost**, enter “edit this file” and confirm. This opens Notes locally. |
| Open a settings page | Try “bhai sound settings kholo”, “display settings kholo”, “open privacy settings” or “open bluetooth”. You make the actual change in that panel. |
| Silence banners | Enter “dnd on” or “dnd off” and confirm. Opening Notifications marks current notifications as read. |
| Adjust audio | Try “volume up”, “volume down” or “mute”. When one app is playing, Ghost offers a change to that app’s volume. Otherwise it offers the Sound panel. Windows owns master volume. |
| Check memory | Enter “system status” or “ram kitni hai”. |
| Ask a question | Type in English or Hinglish and press Enter. Text appears as it arrives. |
| Explain a project file | Select hello.py in Fork, choose **Ask Ghost**, then **Include file** or Ctrl+I. Ask “Is loop ka output kya hoga?” and press Enter. The next typed message includes that one file, up to 8 KiB. |
| Get help with the screen | Type a question and choose **Ask screen** or Ctrl+K. Approve one frame on Windows. Move Ghost aside first if it covers the area of interest. |
| Point to a button | Type “Terminal kaha hai” and press Ctrl+G. Guide minimizes Ghost. A unique matching label can be found using Windows offline text recognition in either mode. |
| Perform a step | Type a goal such as “Click Terminal” and press Ctrl+G. Check the marked target, proposed key or exact text on Windows. |
| Arrange windows | In Guide, try “window left snap karo”, “show all windows”, “workspace 2”, “window ko workspace 3 pe bhejo” or “zoom in”. Each exact shortcut uses the local keyboard controls. |
| Dictate | Ctrl+M requests one short recording. Review the transcript. Say “Guide” before the task to use it in Guide. Speech recognition depends on the installed Windows offline speech language. |
| Listen or keep a reply | Ctrl+R reads up to 700 characters of the latest model reply with a Windows voice. **Save to Notes** creates a new file in the guest Home folder. |
| Stop or restart | Esc stops a pending request. Ctrl+N clears this conversation. In a Windows approval window choose **Stop**, **Cancel** or Esc. |

## Guide and control

Guide works on a still image of the guest. Check the current window and insertion point before approving. Avoid switching windows or typing during an approved action. A changed screen can put a control at a different position. Coordinates are suggestions and can be wrong. Never approve sensitive input or commands in a terminal.

- **Apply** sends the reviewed input to the guest. **Apply + next** requests another frame for a new reviewed step.
- **Revise** discards the proposed step. Enter a new goal and choose **Use goal**. The new frame and API send require fresh approval.
- **Stop** rejects the proposed step. Earlier approved changes remain. Use a Fork checkpoint before experimenting.
- A session is limited to five proposals and about twelve minutes. Restore Ghost from its window or shortcut to see the result. There is no unattended mode.
- Available inputs include click, double-click, right-click, drag, scroll, navigation keys, workspace shortcuts, zoom, Ctrl+S and up to 120 printable ASCII characters on a US keyboard layout. Check both ends of a drag. The green marker shows the start and the gold marker shows the destination. Guide can also highlight a point in the preview or explain a result. It has no command interpreter, system-wide Windows input, continuous video or always-on microphone.

## What leaves the PC

**Local** talks to the installed Ollama service on loopback. When the vision model is missing or uses an unsupported architecture, Windows can recognize visible words and their positions for the local text model. This needs an installed OCR language. Unlabelled icons and photographs may be missed. The launcher does not switch to a cloud model on failure.

**API key** contacts only the selected provider over HTTPS. Recognized desktop phrases and exact Guide shortcuts stay local. Groq Guide can include visible labels and pixel centers from the approved frame to improve positioning. Each request initiated inside Aurora needs a separate Windows review. The optional Live bar uses the per-task approval described above. Check the destination, prompt, history, selected file or full guest frame before sending. Audio is recognized on Windows. Only the approved words can be sent. Screen review shows a thumbnail of the full image. A provider can keep or process submitted data under its own terms. Cancelling cannot recall data already sent or reverse charges.

The launcher keeps the key in process memory. **Clear key**, switching to Local or Off, or closing the launcher discards the active setting. Do not include secrets in a lesson, screenshot or conversation. Ghost keeps up to three plain exchanges in model context in memory. Attached file and screen requests do not enter that history. The window shows the latest twelve exchanges until closed or cleared. Notes, clipboard copies, checkpoints and desktop files can persist separately. Temporary guest frames are removed after reading. No Windows desktop screenshot is taken.

Shut down from the NexusOS menu before closing the launcher. The kit is a private development preview.
