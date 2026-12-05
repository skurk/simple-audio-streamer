inline constexpr char playerHtml[] = R"HTML(<!doctype html>
<html lang="en">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>simple-audio-streamer</title>
<h1>simple-audio-streamer</h1>
<button id="listen">Listen</button>
<button id="stop" disabled>Stop</button>
<p id="status" role="status">Ready</p>
<audio id="audio" controls autoplay></audio>
<script>
'use strict';
const listen = document.getElementById('listen');
const stop = document.getElementById('stop');
const status = document.getElementById('status');
const audio = document.getElementById('audio');
let active;
function finish(session, message) {
	if (active !== session) return;
	active = undefined;
	session.pc.close();
	session.ws.close();
	audio.srcObject = null;
	listen.disabled = false;
	stop.disabled = true;
	status.textContent = message;
}
listen.onclick = () => {
	if (!window.RTCPeerConnection) {
		status.textContent = 'This browser does not support WebRTC.';
		return;
	}
	const session = {
		pc: new RTCPeerConnection({iceServers: []}),
		ws: new WebSocket(`${location.protocol === 'https:' ? 'wss' : 'ws'}://${location.host}/ws`),
		candidates: [],
		messages: Promise.resolve()
	};
	active = session;
	listen.disabled = true;
	stop.disabled = false;
	status.textContent = 'Connecting...';
	// Unlock playback during the user gesture, before the remote track arrives.
	audio.srcObject = new MediaStream();
	audio.play().catch(() => {
		if (active === session) status.textContent = 'Use the audio Play control when connected.';
	});
	session.pc.ontrack = event => {
		if (active !== session) return;
		audio.srcObject = event.streams[0] || new MediaStream([event.track]);
		audio.play().catch(() => {
			if (active === session) status.textContent = 'Connected. Press Play to hear audio.';
		});
	};
	session.pc.onicecandidate = event => {
		if (event.candidate && session.ws.readyState === WebSocket.OPEN) {
			session.ws.send(JSON.stringify({type: 'ice', candidate: event.candidate.candidate,
				mline: event.candidate.sdpMLineIndex}));
		}
	};
	session.pc.onconnectionstatechange = () => {
		if (active !== session) return;
		const state = session.pc.connectionState;
		if (state === 'connected') status.textContent = 'Connected';
		if (state === 'failed') finish(session, 'Connection failed. Check UDP reachability.');
	};
	session.ws.onmessage = event => {
		session.messages = session.messages.then(async () => {
			if (active !== session) return;
			const message = JSON.parse(event.data);
			if (message.type === 'error') {
				finish(session, message.message);
			} else if (message.type === 'offer') {
				await session.pc.setRemoteDescription({type: 'offer', sdp: message.sdp});
				for (const candidate of session.candidates) await session.pc.addIceCandidate(candidate);
				session.candidates = [];
				await session.pc.setLocalDescription(await session.pc.createAnswer());
				if (active === session && session.ws.readyState === WebSocket.OPEN)
					session.ws.send(JSON.stringify({type: 'answer', sdp: session.pc.localDescription.sdp}));
			} else if (message.type === 'ice') {
				const candidate = {candidate: message.candidate, sdpMLineIndex: message.mline};
				if (session.pc.remoteDescription) await session.pc.addIceCandidate(candidate);
				else session.candidates.push(candidate);
			} else {
				throw new Error('Unknown signaling message');
			}
		}).catch(error => finish(session, `Signaling failed: ${error.message}`));
	};
	session.ws.onerror = () => finish(session, 'Cannot connect: server unavailable or another listener is connected.');
	session.ws.onclose = () => finish(session, 'Stream ended or server disconnected.');
};
stop.onclick = () => { if (active) finish(active, 'Stopped'); };
window.addEventListener('pagehide', () => { if (active) finish(active, 'Stopped'); });
</script>
</html>
)HTML";
