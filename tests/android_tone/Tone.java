// A 440 Hz tone through Android's own audio stack (AudioTrack -> AudioFlinger -> the audio HAL -> ALSA -> the
// kernel's HD Audio driver), for tests/test_x64_android.py --audio. Run inside Android as the shell user:
//     CLASSPATH=/data/nexus/tone.dex app_process /system/bin Tone [seconds]
// The test builds tone.dex from this file (javac + the Android SDK's d8) and checks what QEMU's wav backend recorded.
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;

public class Tone {
    public static void main(String[] args) throws Exception {
        int rate = 48000;
        int seconds = args.length > 0 ? Integer.parseInt(args[0]) : 3;
        short[] pcm = new short[rate * 2 * seconds];
        for (int i = 0; i < rate * seconds; i++) {
            short v = (short) (Math.sin(2 * Math.PI * 440 * i / rate) * 12000);
            pcm[2 * i] = v;
            pcm[2 * i + 1] = v;
        }
        AudioTrack track = new AudioTrack.Builder()
                .setAudioAttributes(new AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
                .setAudioFormat(new AudioFormat.Builder()
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .setSampleRate(rate)
                        .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).build())
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setBufferSizeInBytes(rate * 4 / 5)
                .build();
        track.play();
        int written = track.write(pcm, 0, pcm.length);
        System.out.println("tone: wrote " + written + " of " + pcm.length + " samples, play state " + track.getPlayState());
        Thread.sleep(500);
        track.stop();
        track.release();
    }
}
