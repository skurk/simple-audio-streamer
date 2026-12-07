# simple-audio-streamer

This project provides a minimalist, ultra-simple WebRTC audio streamer from any audio source to a web client.

## What is this?

This is a minimalist command-line audio streamer written in C++ for Linux.
It provides a simple web server on the given port using TCP, while the audio is streamed on the same port using UDP using low-latency WebRTC.
It supports a range of audio sources, such as PulseAudio and Alsa, as well as being able to generate a test tone, play a local audio file, or use to forward an external audio stream.

## License

The simple-audio-streamer is released under the GNU General Public License v3.0.

## How to build

If you are using Ubuntu, the following packages are required and can be installed with:

`sudo apt install libsoup-3.0 json-glib-1.0 gstreamer-1.0 gstreamer-sdp-1.0 gstreamer-webrtc-1.0`

If you are running another Linux variant, the above should give you some clues on what to install.

## How to run

<strong>PulseAudio example:</strong>
<ul>
  First, list the available sources:
  <pre>$ pactl list short sources</pre>

  Then, find the audio source you want.
  <pre>
  49      alsa_output.pci-0000_00_1b.0.analog-stereo.monitor      PipeWire        s32le 2ch 48000Hz       SUSPENDED
  50      alsa_input.pci-0000_00_1b.0.analog-stereo       PipeWire        s32le 2ch 48000Hz       SUSPENDED
  51      alsa_output.usb-Burr-Brown_from_TI_USB_Audio_CODEC-00.analog-stereo.monitor     PipeWire        s16le 2ch 48000Hz       SUSPENDED
  52      alsa_input.usb-Burr-Brown_from_TI_USB_Audio_CODEC-00.analog-stereo      PipeWire        s16le 2ch 48000Hz      SUSPENDED
  </pre>

  Let's say we want to use #51, which is the output audio from the ICom IC-7300, and we want to stream this on TCP/UDP port 7300:

  <pre>./simple-audio-streamer --port 7300 \
      --source 'pulsesrc device=alsa_output.usb-Burr-Brown_from_TI_USB_Audio_CODEC-00.analog-stereo.monitor'</pre>
</ul>

<strong>Alsa example:</strong>
<ul>
  <pre>./simple-audio-streamer --source 'alsasrc device=hw:1,0' --port 7300</pre>
</ul>

<strong>Stream local audio file:</strong>
<ul>
  <pre>./simple-audio-streamer --source '/home/user/Music/song.flac' --port 7300</pre>
</ul>

<strong>Forward network audio source:</strong>
<ul>
  <pre>./simple-audio-streamer --source 'https://example.org/live.mp3' --port 7300</pre>
</ul>

<strong>Play a test tone:</strong>
<ul>
  <pre>./simple-audio-streamer --source 'audiotestsrc is-live=true wave=sine' --port 7300</pre>
</ul>

You obviously need to add the parameters for ssl certificates as well. LetsEncrypt can provide you with easy alternatives here.

## Network ports

If your server is behind a NAT and you want to access it from the outside, forward both TCP and UDP packets.
TCP is used for the built-in HTML server, UDP is used for the live audio stream.

## Security warning

<strong>No authorization</strong> is required to access this service.

Use at your own risk.

## Author

73 de LB5SH Stian
