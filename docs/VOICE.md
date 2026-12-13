# Offline voice and reading assistant

Nexus Voice recognizes prerecorded US English speech, answers a small set of commands, and finds passages in a local text document. It runs inside the x86-64 guest on the CPU. It never opens a microphone, uploads recordings, saves transcripts or contacts a remote service. You can redirect a transcript to a file yourself.

## Start in Aurora

Put a short WAV and a plain text document in a dedicated project directory. Start a disposable preview from the repository root.

```bat
build.bat preview --voice --project C:\Examples\Voice --open shell
```

For a new persistent workspace, include `--voice` when creating it. In Aurora's interactive Shell, run `/usr/bin/nexus-voice --assistant` and enter one request per line. Type `voice clip.wav` to use a recording, `show commands` for examples, and `exit` to leave. A recognized app name requires typing `yes` at an interactive terminal. Opening the app ends the assistant session.

To explore a document, run `nexus-voice --assistant guide.txt`. Type a question or topic, enter `voice question.wav` to speak through a recording, or type `summary`. Document mode only reads the selected file. It cannot launch apps.

## One request at a time

| Shell command | Result |
| --- | --- |
| `nexus-voice --transcribe clip.wav` | Decode speech with the general English language model. |
| `nexus-voice --command clip.wav` | Answer a supported request or preview the app launch. |
| `nexus-voice --run clip.wav` | Allow an app launch after interactive confirmation. |
| `nexus-voice --ask "what is seven times six"` | Print 42. Typed app requests only preview the launch. |
| `nexus-voice --find guide.txt "opening archives"` | Rank source passages by matching words. |
| `nexus-voice --search guide.txt question.wav` | Transcribe the question and find matching passages. |
| `nexus-voice --summarize guide.txt` | Select up to three sentences in source order with line numbers. |

Command mode accepts “what time is it”, “what is the date”, “show commands”, and arithmetic with whole numbers zero through twenty and the operators plus, minus, times and divided by. Say “open” or “launch” followed by calculator, calendar, files, notes, photos, paint, settings, terminal, activity monitor or notifications. Only these fixed Aurora applications can launch. Speech never becomes a shell command or an argument path.

Use a regular 16-bit PCM WAV file, mono or stereo, 16–48 kHz, 0.2–30 seconds long. For best results, record clear US English in 16 kHz mono. The command grammar can mishear unfamiliar phrases as supported ones. General dictation can make mistakes, especially with names and noise.

Reading mode accepts a regular English plain text file up to 512 KiB, 8,192 sentences and 90,000 indexed terms including the query. It uses BM25 word ranking and a separate extractive summarizer that discounts words already represented. Answers quote source text. It does not generate new prose or answer general knowledge questions.

## Model and verification

The host needs internet only for the first download of [Debian PocketSphinx 5.1.1 and its US English model](https://deb.debian.org/debian/pool/main/p/pocketsphinx/). Run `python -I arch/x86_64/nexus_voice.py` to populate the cache. Set `NEXUS_VOICE_CACHE` to choose a different cache directory. Both packages have exact byte counts and SHA-256 pins. The staging helper extracts only the named library, model data and copyright notices, and builds a guest executable using Zig. The staged files occupy about 38 MB.

Run `python -I tests/test_nexus_voice.py` on Windows with an English US desktop voice, Zig, QEMU, a built x86-64 kernel and the unpacked browser runtime. Set `NEXUS_VOICE_TEST_OUT` to use a separate build directory. Windows SAPI synthesizes two WAVs to temporary files. A disposable ext4 guest with networking disabled tests command recognition, dictation, arithmetic, document ranking, malformed and silent input, and the installed interactive binary. The test uses Microsoft Zira when available. Other voices may give different recognition results. It does not exercise a physical audio device or start graphical apps.
