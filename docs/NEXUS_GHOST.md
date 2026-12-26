# Nexus Ghost for NexusOS

Ghost opens inside Aurora. It helps with the guest desktop, project files and screen questions. Windows runs the model connection and displays the approval prompts. It never gives the guest a general network connection, a shared host directory or an API credential.

## Start in a clean desktop

1. Extract the Windows kit to a local folder. You need Python 3.11 or newer with Tk, QEMU for Windows in C:\Program Files\qemu, 2 GiB of guest memory and space for a 160 MiB desktop template.
2. Open **Start Nexus Ghost.cmd** and choose **Ghost settings**.
3. For an external model, select **API key** and choose OpenAI, OpenRouter, Gemini or Groq. Enter an available chat model ID and the matching key. Use a model that accepts images for screen questions and Guide. **Test connection** sends one short test question to that provider and shows the time to the complete response. **Use API model** applies the setting for the current launcher process. Requests may cost money.
4. For local use, choose **Local**. The default uses Ollama on this PC with llama3.2:3b for text and llama3.2-vision:11b for pictures. The kit includes no weights and performs no downloads. **Off** disconnects the model bridge. Direct desktop shortcuts still work.
5. Choose **Demo** to create a new desktop, then **Launch desktop**. Earlier Fork desktops retain their original kernel and apps. To move a lesson, export its selected files and import them as a new desktop. The [Fork guide](NEXUS_FORK.md) covers checkpoints, imports and sharing.
6. Press **Ctrl+Shift+Space** in Aurora or select **Nexus Ghost** in Launchpad. You can also select a project file and click **Ask Ghost** in Nexus Fork.

## Try a task

| What you want | How to do it |
| --- | --- |
| Start an app | Enter “notes kholo”, “open calculator” or “study mode”. Check the suggested action, then click the button. Study mode opens Files, Notes and Terminal in the guest. |
| Check memory | Enter “system status” or “ram kitni hai”. |
| Ask a question | Type in English or Hinglish and press Enter. Text appears as it arrives. |
| Explain a project file | Select hello.py in Fork, choose **Ask Ghost**, then **Include file** or Ctrl+I. Ask “Is loop ka output kya hoga?” and press Enter. The next typed message includes that one file, up to 8 KiB. |
| Get help with the screen | Type a question and choose **Ask screen** or Ctrl+K. Approve one frame on Windows. Move Ghost aside first if it covers the area of interest. |
| Point to a button | Type “Terminal kaha hai” and press Ctrl+G. Guide minimizes Ghost. In Local mode, a unique visible label can be found using offline Windows text recognition alone. |
| Perform a step | Type a goal such as “Click Terminal” and press Ctrl+G. Check the marked target, proposed key or exact text on Windows. |
| Dictate | Ctrl+M requests one short recording. Review the transcript. Say “Guide” before the task to use it in Guide. Speech recognition depends on the installed Windows offline speech language. |
| Listen or keep a reply | Ctrl+R reads up to 700 characters of the latest model reply with a Windows voice. **Save to Notes** creates a new file in the guest Home folder. |
| Stop or restart | Esc stops a pending request. Ctrl+N clears this conversation. In a Windows approval window choose **Stop**, **Cancel** or Esc. |

## Guide and control

Guide works on a still image of the guest. Check the current window and insertion point before approving. Avoid switching windows or typing during an approved action. A changed screen can put a control at a different position. Coordinates are suggestions and can be wrong. Never approve sensitive input or commands in a terminal.

- **Apply** sends the reviewed input to the guest. **Apply + next** requests another frame for a new reviewed step.
- **Revise** discards the proposed step. Enter a new goal and choose **Use goal**. The new frame and API send require fresh approval.
- **Stop** rejects the proposed step. Earlier approved changes remain. Use a Fork checkpoint before experimenting.
- A session is limited to five proposals and about twelve minutes. Restore Ghost from its window or shortcut to see the result. There is no unattended mode.
- Available inputs include one click, scrolling, a small set of navigation shortcuts and up to 120 printable ASCII characters on a US keyboard layout. Guide can also highlight a point in the preview or explain a result. It has no command interpreter, system-wide Windows input, continuous video or always-on microphone.

## What leaves the PC

**Local** talks to the installed Ollama service on loopback. When the vision model is missing or uses an unsupported architecture, Windows can recognize visible words and their positions for the local text model. This needs an installed OCR language. Unlabelled icons and photographs may be missed. The launcher does not switch to a cloud model on failure.

**API key** contacts only the selected provider over HTTPS. Every model request from the guest needs a separate Windows review. Check the destination, prompt, history, selected file or full guest frame before sending. Audio is recognized on Windows. Only the approved words can be sent. Screen review shows a thumbnail of the full image. A provider can keep or process submitted data under its own terms. Cancelling cannot recall data already sent or reverse charges.

The launcher keeps the key in process memory. **Clear key**, switching to Local or Off, or closing the launcher discards the active setting. Do not include secrets in a lesson, screenshot or conversation. Ghost keeps up to three plain exchanges in model context in memory. Attached file and screen requests do not enter that history. The window shows the latest twelve exchanges until closed or cleared. Notes, clipboard copies, checkpoints and desktop files can persist separately. Temporary guest frames are removed after reading. No Windows desktop screenshot is taken.

Shut down from the NexusOS menu before closing the launcher. The kit is a private development preview.
