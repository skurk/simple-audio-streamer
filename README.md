# simple-audio-streamer

This project provides a minimalist, ultra-simple WebRTC audio streamer from any audio source to a web client.

## What is this?

simple-audio-streamer is a minimalist command line audio streaming written in C++, which should run on most Liunux variants.
It provides a simple web server on the given port using TCP, and audio is streamed using UDP over the same port using low-latency WebRTC.

## How to build

If you are using Ubuntu, the following packages are required:

`sudo apt install libsoup-3.0 json-glib-1.0 gstreamer-1.0 gstreamer-sdp-1.0 gstreamer-webrtc-1.0`

## How to run

PulseAudio example:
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

## Network ports

If your server is behind a NAT and you want to access it from the outside, forward both TCP and UDP packets.
TCP is used for the built-in HTML page, UDP is used for the audio stream.

No authorization is required to access the service. Use at your own risk.

## Author

73 de LB5SH Stian
