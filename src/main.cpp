#include "playerhtml.hpp"

#include <gst/gst.h>
#include <gst/sdp/sdp.h>
#include <gst/webrtc/webrtc.h>
#include <glib-unix.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

#include <charconv>
#include <csignal>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
constexpr gsize maxMessageSize = 65536;

void dispatch(std::function<void()> action) {
	// Always enqueue: GStreamer callbacks may run on streaming/signaling threads.
	g_idle_add_full(G_PRIORITY_DEFAULT, [](gpointer data) -> gboolean {
		(*static_cast<std::function<void()>*>(data))();
		return G_SOURCE_REMOVE;
	}, new std::function<void()>(std::move(action)), [](gpointer data) {
		delete static_cast<std::function<void()>*>(data);
	});
}

struct Options {
	std::string source;
	std::string stun;
	std::string tlsCert;
	std::string tlsKey;
	guint port = 0;
};

void usage(std::ostream& out) {
	out << "Usage: simple-audio-streamer --source SOURCE --port PORT --tls-cert CERT --tls-key KEY [--stun-server stun://HOST:PORT]\n"
		<< "SOURCE: local file, GStreamer URI, or raw-audio source expression.\n"
		<< "CERT and KEY: PEM certificate chain and matching private key files.\n"
		<< "Example: simple-audio-streamer --source 'audiotestsrc is-live=true' --port 8080 --tls-cert cert.pem --tls-key key.pem\n"
		<< "Open https://SERVER:PORT/; allow TCP and UDP on PORT. One listener only.\n";
}

bool parseOptions(int argc, char** argv, Options& options) {
	for (int i = 1; i < argc; ++i) {
		const std::string name = argv[i];
		if (name != "--source" && name != "--port" && name != "--stun-server"
			&& name != "--tls-cert" && name != "--tls-key") {
			std::cerr << "Unknown argument: " << name << '\n';
			return false;
		}
		if (++i == argc || argv[i][0] == '\0') {
			std::cerr << "Missing value for " << name << '\n';
			return false;
		}
		const std::string value = argv[i];
		if (name == "--source" && options.source.empty()) options.source = value;
		else if (name == "--stun-server" && options.stun.empty()) options.stun = value;
		else if (name == "--tls-cert" && options.tlsCert.empty()) options.tlsCert = value;
		else if (name == "--tls-key" && options.tlsKey.empty()) options.tlsKey = value;
		else if (name == "--port" && options.port == 0) {
			unsigned port = 0;
			const auto result = std::from_chars(value.data(), value.data() + value.size(), port);
			if (result.ec != std::errc{} || result.ptr != value.data() + value.size()
				|| port == 0 || port > 65535) {
				std::cerr << "Port must be an integer in 1-65535.\n";
				return false;
			}
			options.port = port;
		} else {
			std::cerr << "Duplicate argument: " << name << '\n';
			return false;
		}
	}
	if (options.source.empty() || options.port == 0 || options.tlsCert.empty() || options.tlsKey.empty()) {
		std::cerr << "--source, --port, --tls-cert and --tls-key are required.\n";
		return false;
	}
	if (!options.stun.empty() && options.stun.compare(0, 7, "stun://") != 0) {
		std::cerr << "STUN server must use stun://HOST:PORT.\n";
		return false;
	}
	return true;
}

void sendJson(SoupWebsocketConnection* socket, const char* type,
			  const char* key, const std::string& value, int mline = -1) {
	if (soup_websocket_connection_get_state(socket) != SOUP_WEBSOCKET_STATE_OPEN) return;
	JsonBuilder* builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "type");
	json_builder_add_string_value(builder, type);
	json_builder_set_member_name(builder, key);
	json_builder_add_string_value(builder, value.c_str());
	if (mline >= 0) {
		json_builder_set_member_name(builder, "mline");
		json_builder_add_int_value(builder, mline);
	}
	json_builder_end_object(builder);
	JsonNode* root = json_builder_get_root(builder);
	JsonGenerator* generator = json_generator_new();
	json_generator_set_root(generator, root);
	gchar* text = json_generator_to_data(generator, nullptr);
	soup_websocket_connection_send_text(socket, text);
	g_free(text);
	json_node_free(root);
	g_object_unref(generator);
	g_object_unref(builder);
}

const char* stringMember(JsonObject* object, const char* name) {
	JsonNode* node = json_object_get_member(object, name);
	if (!node || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return nullptr;
	return json_node_get_string(node);
}

class Session : public std::enable_shared_from_this<Session> {
public:
	Session(const Options& options, SoupWebsocketConnection* socket,
			std::function<void()> released)
		: options_(options), socket_(SOUP_WEBSOCKET_CONNECTION(g_object_ref(socket))),
		  released_(std::move(released)) {}

	~Session() {
		if (pipeline_) gst_object_unref(pipeline_);
		if (webrtc_) gst_object_unref(webrtc_);
		g_object_unref(socket_);
	}

	void start() {
		soup_websocket_connection_set_max_incoming_payload_size(socket_, maxMessageSize);
		soup_websocket_connection_set_keepalive_interval(socket_, 10);
		g_signal_connect(socket_, "message", G_CALLBACK(onMessage), this);
		g_signal_connect(socket_, "closed", G_CALLBACK(onClosed), this);
		g_signal_connect(socket_, "error", G_CALLBACK(onSocketError), this);

		GError* error = nullptr;
		pipeline_ = gst_parse_launch(
			"audioconvert name=convert ! audioresample ! "
			"audio/x-raw,rate=48000,channels=2 ! "
			"opusenc bitrate=64000 inband-fec=true packet-loss-percentage=5 ! "
			"rtpopuspay pt=96 ! application/x-rtp,media=audio,encoding-name=OPUS,payload=96 ! "
			"identity sync=true ! webrtcbin name=peer bundle-policy=max-bundle", &error);
		if (error || !pipeline_) {
			const std::string message = error ? error->message : "Cannot construct audio pipeline";
			g_clear_error(&error);
			stop(message);
			return;
		}
		webrtc_ = gst_bin_get_by_name(GST_BIN(pipeline_), "peer");
		GstWebRTCICE* ice = nullptr;
		g_object_get(webrtc_, "ice-agent", &ice, nullptr);
		if (!ice || !g_object_class_find_property(G_OBJECT_GET_CLASS(ice), "min-rtp-port")
				 || !g_object_class_find_property(G_OBJECT_GET_CLASS(ice), "max-rtp-port")) {
			if (ice) gst_object_unref(ice);
			stop("GStreamer ICE backend does not support fixing the UDP port");
			return;
		}
		g_object_set(ice, "min-rtp-port", options_.port, "max-rtp-port", options_.port, nullptr);
		GObject* agent = nullptr;
		if (g_object_class_find_property(G_OBJECT_GET_CLASS(ice), "agent"))
			g_object_get(ice, "agent", &agent, nullptr);
		if (!agent || !g_object_class_find_property(G_OBJECT_GET_CLASS(agent), "ice-tcp")) {
			if (agent) g_object_unref(agent);
			gst_object_unref(ice);
			stop("GStreamer ICE backend must support UDP-only transport");
			return;
		}
		// ICE-TCP would contend with HTTP for the same TCP port.
		g_object_set(agent, "ice-tcp", FALSE, "upnp", FALSE, nullptr);
		g_object_unref(agent);
		gst_object_unref(ice);
		if (!options_.stun.empty()) g_object_set(webrtc_, "stun-server", options_.stun.c_str(), nullptr);
		GstWebRTCRTPTransceiver* transceiver = nullptr;
		g_signal_emit_by_name(webrtc_, "get-transceiver", 0, &transceiver);
		if (!transceiver) {
			stop("Cannot create audio transceiver");
			return;
		}
		g_object_set(transceiver, "direction", GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY, nullptr);
		gst_object_unref(transceiver);

		std::string uri;
		if (g_file_test(options_.source.c_str(), G_FILE_TEST_IS_REGULAR)) {
			gchar* absolute = g_canonicalize_filename(options_.source.c_str(), nullptr);
			gchar* fileUri = gst_filename_to_uri(absolute, &error);
			g_free(absolute);
			if (fileUri) { uri = fileUri; g_free(fileUri); }
			if (error) {
				const std::string message = error->message;
				g_clear_error(&error);
				stop(message);
				return;
			}
		} else if (gst_uri_is_valid(options_.source.c_str())) uri = options_.source;

		GstElement* source = nullptr;
		if (!uri.empty()) {
			source = gst_element_factory_make("uridecodebin", "source");
			if (source) {
				GstCaps* caps = gst_caps_from_string("audio/x-raw");
				g_object_set(source, "uri", uri.c_str(), "caps", caps,
							 "expose-all-streams", FALSE, nullptr);
				gst_caps_unref(caps);
				g_signal_connect(source, "pad-added", G_CALLBACK(onAudioPad), this);
			}
		} else source = gst_parse_bin_from_description(options_.source.c_str(), TRUE, &error);
		if (error || !source) {
			const std::string message = error ? error->message : "Cannot create source decoder";
			g_clear_error(&error);
			if (source) gst_object_unref(source);
			stop(message);
			return;
		}
		gst_bin_add(GST_BIN(pipeline_), source);
		if (uri.empty()) {
			GstElement* convert = gst_bin_get_by_name(GST_BIN(pipeline_), "convert");
			const bool linked = gst_element_link(source, convert);
			gst_object_unref(convert);
			if (!linked) {
				stop("Source expression must expose a raw-audio output pad");
				return;
			}
		}
		GstPad* rtpSink = gst_element_get_static_pad(webrtc_, "sink_0");
		gst_pad_add_probe(rtpSink, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, onRtpEvent, this, nullptr);
		gst_object_unref(rtpSink);
		g_signal_connect(webrtc_, "on-negotiation-needed", G_CALLBACK(onNegotiation), this);
		g_signal_connect(webrtc_, "on-ice-candidate", G_CALLBACK(onIce), this);
		g_signal_connect(webrtc_, "notify::connection-state", G_CALLBACK(onState), this);
		g_signal_connect(webrtc_, "notify::ice-connection-state", G_CALLBACK(onState), this);
		GstBus* bus = gst_element_get_bus(pipeline_);
		busWatch_ = gst_bus_add_watch(bus, onBus, this);
		gst_object_unref(bus);
		timeout_ = g_timeout_add_seconds(30, onTimeout, this);
		if (gst_element_set_state(pipeline_, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
			stop("Audio pipeline could not start; check the source and installed plugins");
	}

	void stop(const std::string& reason = {}) {
		if (stopped_) return;
		stopped_ = true;
		if (!reason.empty()) {
			std::cerr << "Session: " << reason << '\n';
			sendJson(socket_, "error", "message", reason);
		}
		if (timeout_) { g_source_remove(timeout_); timeout_ = 0; }
		if (eofTimer_) { g_source_remove(eofTimer_); eofTimer_ = 0; }
		if (busWatch_) { g_source_remove(busWatch_); busWatch_ = 0; }
		g_signal_handlers_disconnect_by_data(socket_, this);
		if (webrtc_) g_signal_handlers_disconnect_by_data(webrtc_, this);
		if (pipeline_) gst_element_set_state(pipeline_, GST_STATE_NULL);
		if (soup_websocket_connection_get_state(socket_) == SOUP_WEBSOCKET_STATE_OPEN)
			soup_websocket_connection_close(socket_, SOUP_WEBSOCKET_CLOSE_NORMAL, "Session ended");
		std::cout << "Listener released\n";
		// Release only after callbacks on the current stack have returned.
		dispatch([self = shared_from_this()] { self->released_(); });
	}

private:
	struct PromiseContext {
		std::shared_ptr<Session> session;
		std::string operation;
	};

	GstPromise* promise(const char* operation) {
		return gst_promise_new_with_change_func(onPromise,
			new PromiseContext{shared_from_this(), operation}, [](gpointer data) {
				delete static_cast<PromiseContext*>(data);
			});
	}

	static void onPromise(GstPromise* promise, gpointer data) {
		auto* context = static_cast<PromiseContext*>(data);
		const auto self = context->session;
		const auto operation = context->operation;
		std::string error;
		GstWebRTCSessionDescription* offer = nullptr;
		if (gst_promise_wait(promise) != GST_PROMISE_RESULT_REPLIED) {
			error = operation + " was interrupted";
		} else if (const GstStructure* reply = gst_promise_get_reply(promise)) {
			GError* detail = nullptr;
			if (gst_structure_get(reply, "error", G_TYPE_ERROR, &detail, nullptr) && detail) {
				error = operation + ": " + detail->message;
				g_error_free(detail);
			}
			if (operation == "create-offer" && error.empty()
				&& !gst_structure_get(reply, "offer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &offer, nullptr))
				error = "No SDP offer returned";
		} else if (operation == "create-offer") error = "Empty SDP offer response";
		auto description = std::shared_ptr<GstWebRTCSessionDescription>(offer,
			[](GstWebRTCSessionDescription* value) { if (value) gst_webrtc_session_description_free(value); });
		dispatch([self, operation, error, description] {
			if (self->stopped_) return;
			if (!error.empty()) { self->stop(error); return; }
			if (operation == "create-offer") {
				gchar* sdp = gst_sdp_message_as_text(description->sdp);
				self->offer_ = sdp;
				g_free(sdp);
				g_signal_emit_by_name(self->webrtc_, "set-local-description", description.get(),
									  self->promise("set-local-description"));
			} else if (operation == "set-local-description") {
				self->offerSent_ = true;
				sendJson(self->socket_, "offer", "sdp", self->offer_);
			} else if (operation == "set-remote-description") {
				self->remoteSet_ = true;
				for (const auto& candidate : self->remoteCandidates_)
					g_signal_emit_by_name(self->webrtc_, "add-ice-candidate", candidate.first,
										  candidate.second.c_str());
				self->remoteCandidates_.clear();
			}
		});
		gst_promise_unref(promise);
	}

	static void onNegotiation(GstElement*, gpointer data) {
		auto self = static_cast<Session*>(data)->shared_from_this();
		dispatch([self] {
			if (self->stopped_ || self->negotiating_) return;
			self->negotiating_ = true;
			g_signal_emit_by_name(self->webrtc_, "create-offer", nullptr, self->promise("create-offer"));
		});
	}

	static void onIce(GstElement*, guint mline, gchar* candidate, gpointer data) {
		auto self = static_cast<Session*>(data)->shared_from_this();
		const std::string value = candidate ? candidate : "";
		dispatch([self, mline, value] {
			if (!self->stopped_) sendJson(self->socket_, "ice", "candidate", value, static_cast<int>(mline));
		});
	}

	static void onState(GObject*, GParamSpec*, gpointer data) {
		auto self = static_cast<Session*>(data)->shared_from_this();
		dispatch([self] {
			if (self->stopped_) return;
			GstWebRTCPeerConnectionState state;
			GstWebRTCICEConnectionState ice;
			g_object_get(self->webrtc_, "connection-state", &state, "ice-connection-state", &ice, nullptr);
			if (state == GST_WEBRTC_PEER_CONNECTION_STATE_FAILED || ice == GST_WEBRTC_ICE_CONNECTION_STATE_FAILED) {
				self->stop("WebRTC connection failed; check UDP port reachability");
			} else if (ice == GST_WEBRTC_ICE_CONNECTION_STATE_DISCONNECTED) {
				if (self->timeout_) g_source_remove(self->timeout_);
				self->timeout_ = g_timeout_add_seconds(10, onTimeout, self.get());
			} else if (state == GST_WEBRTC_PEER_CONNECTION_STATE_CONNECTED) {
				if (self->timeout_) { g_source_remove(self->timeout_); self->timeout_ = 0; }
			}
		});
	}

	static void onAudioPad(GstElement*, GstPad* pad, gpointer data) {
		auto* self = static_cast<Session*>(data);
		GstCaps* caps = gst_pad_get_current_caps(pad);
		if (!caps) caps = gst_pad_query_caps(pad, nullptr);
		const bool audio = caps && !gst_caps_is_empty(caps) && !gst_caps_is_any(caps)
			&& g_str_has_prefix(gst_structure_get_name(gst_caps_get_structure(caps, 0)), "audio/x-raw");
		if (caps) gst_caps_unref(caps);
		if (!audio) return;
		GstElement* convert = gst_bin_get_by_name(GST_BIN(self->pipeline_), "convert");
		GstPad* sink = gst_element_get_static_pad(convert, "sink");
		if (!gst_pad_is_linked(sink) && gst_pad_link(pad, sink) != GST_PAD_LINK_OK) {
			auto owner = self->shared_from_this();
			dispatch([owner] { owner->stop("Cannot link decoded audio to encoder"); });
		}
		gst_object_unref(sink);
		gst_object_unref(convert);
	}

	void finishSource() {
		if (stopped_ || eofTimer_) return;
		// Allow the receiver's jitter buffer to play the final audio packets.
		eofTimer_ = g_timeout_add(500, [](gpointer data) -> gboolean {
			auto* self = static_cast<Session*>(data);
			self->eofTimer_ = 0;
			self->stop("Audio source reached end of stream");
			return G_SOURCE_REMOVE;
		}, this);
	}

	static GstPadProbeReturn onRtpEvent(GstPad*, GstPadProbeInfo* info, gpointer data) {
		// WebRTC's internal live receive path prevents a pipeline-wide EOS message.
		if (GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info)) == GST_EVENT_EOS) {
			auto self = static_cast<Session*>(data)->shared_from_this();
			dispatch([self] { self->finishSource(); });
		}
		return GST_PAD_PROBE_OK;
	}

	static gboolean onBus(GstBus*, GstMessage* message, gpointer data) {
		auto* self = static_cast<Session*>(data);
		if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
			GError* error = nullptr;
			gchar* debug = nullptr;
			gst_message_parse_error(message, &error, &debug);
			const std::string reason = error->message;
			std::cerr << "GStreamer [" << GST_OBJECT_NAME(message->src) << "]: "
					  << (debug ? debug : "no diagnostic details") << '\n';
			g_error_free(error);
			g_free(debug);
			self->busWatch_ = 0;
			self->stop(reason);
			return G_SOURCE_REMOVE;
		}
		if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS) {
			self->busWatch_ = 0;
			self->finishSource();
			return G_SOURCE_REMOVE;
		}
		return G_SOURCE_CONTINUE;
	}

	static gboolean onTimeout(gpointer data) {
		auto* self = static_cast<Session*>(data);
		self->timeout_ = 0;
		self->stop("WebRTC connection timed out");
		return G_SOURCE_REMOVE;
	}

	static void onMessage(SoupWebsocketConnection*, gint type, GBytes* bytes, gpointer data) {
		auto* self = static_cast<Session*>(data);
		gsize size = 0;
		const auto* text = static_cast<const gchar*>(g_bytes_get_data(bytes, &size));
		if (type != SOUP_WEBSOCKET_DATA_TEXT || size == 0 || size > maxMessageSize
			|| std::memchr(text, '\0', size)) {
			self->stop("Expected a bounded JSON text signaling message");
			return;
		}
		JsonParser* parser = json_parser_new();
		GError* error = nullptr;
		if (!json_parser_load_from_data(parser, text, static_cast<gssize>(size), &error)) {
			const std::string reason = std::string("Invalid signaling JSON: ") + error->message;
			g_clear_error(&error);
			g_object_unref(parser);
			self->stop(reason);
			return;
		}
		JsonNode* root = json_parser_get_root(parser);
		if (!root || !JSON_NODE_HOLDS_OBJECT(root)) {
			g_object_unref(parser);
			self->stop("Signaling message must be a JSON object");
			return;
		}
		JsonObject* object = json_node_get_object(root);
		const char* kind = stringMember(object, "type");
		std::string failure;
		if (kind && std::strcmp(kind, "answer") == 0) {
			const char* sdp = stringMember(object, "sdp");
			GstSDPMessage* message = nullptr;
			if (!self->offerSent_ || self->answerReceived_ || !sdp || !*sdp)
				failure = "Unexpected or invalid SDP answer";
			else {
				gst_sdp_message_new(&message);
				if (gst_sdp_message_parse_buffer(reinterpret_cast<const guint8*>(sdp),
						static_cast<guint>(std::strlen(sdp)), message) != GST_SDP_OK
					|| gst_sdp_message_medias_len(message) != 1
					|| std::strcmp(gst_sdp_media_get_media(gst_sdp_message_get_media(message, 0)), "audio") != 0
					|| !gst_sdp_media_get_attribute_val(gst_sdp_message_get_media(message, 0), "rtcp-mux")) {
					failure = "Answer must contain one RTCP-multiplexed audio track";
					gst_sdp_message_free(message);
				} else {
					self->answerReceived_ = true;
					GstWebRTCSessionDescription* answer = gst_webrtc_session_description_new(GST_WEBRTC_SDP_TYPE_ANSWER, message);
					g_signal_emit_by_name(self->webrtc_, "set-remote-description", answer,
										  self->promise("set-remote-description"));
					gst_webrtc_session_description_free(answer);
				}
			}
		} else if (kind && std::strcmp(kind, "ice") == 0) {
			const char* candidate = stringMember(object, "candidate");
			JsonNode* index = json_object_get_member(object, "mline");
			if (!candidate || !g_str_has_prefix(candidate, "candidate:") || !index
				|| !JSON_NODE_HOLDS_VALUE(index) || json_node_get_value_type(index) != G_TYPE_INT64
				|| json_node_get_int(index) != 0)
				failure = "Invalid ICE candidate or audio m-line index";
			else if (self->remoteSet_)
				g_signal_emit_by_name(self->webrtc_, "add-ice-candidate", 0u, candidate);
			else if (self->remoteCandidates_.size() < 64)
				self->remoteCandidates_.emplace_back(0u, candidate);
			else failure = "Too many queued ICE candidates";
		} else failure = "Unknown signaling message type";
		g_object_unref(parser);
		if (!failure.empty()) self->stop(failure);
	}

	static void onClosed(SoupWebsocketConnection*, gpointer data) {
		static_cast<Session*>(data)->stop();
	}

	static void onSocketError(SoupWebsocketConnection*, GError* error, gpointer data) {
		static_cast<Session*>(data)->stop(std::string("WebSocket error: ") + error->message);
	}

	const Options& options_;
	SoupWebsocketConnection* socket_;
	std::function<void()> released_;
	GstElement* pipeline_ = nullptr;
	GstElement* webrtc_ = nullptr;
	guint busWatch_ = 0;
	guint timeout_ = 0;
	guint eofTimer_ = 0;
	bool stopped_ = false;
	bool negotiating_ = false;
	bool offerSent_ = false;
	bool answerReceived_ = false;
	bool remoteSet_ = false;
	std::string offer_;
	std::vector<std::pair<guint, std::string>> remoteCandidates_;
};

class Application {
public:
	explicit Application(Options options) : options_(std::move(options)) {
		loop_ = g_main_loop_new(nullptr, FALSE);
		server_ = soup_server_new("server-header", "Streamux", nullptr);
	}
	~Application() {
		soup_server_disconnect(server_);
		if (session_) session_->stop();
		// Drain queued session releases before the application they capture is destroyed.
		while (g_main_context_pending(nullptr)) g_main_context_iteration(nullptr, FALSE);
		g_object_unref(server_);
		g_main_loop_unref(loop_);
	}

	int run() {
		GError* error = nullptr;
		GTlsCertificate* certificate = g_tls_certificate_new_from_files(
			options_.tlsCert.c_str(), options_.tlsKey.c_str(), &error);
		if (!certificate) {
			std::cerr << "Cannot load TLS certificate and key: " << error->message << '\n';
			g_error_free(error);
			return 1;
		}
		soup_server_set_tls_certificate(server_, certificate);
		g_object_unref(certificate);
		soup_server_add_handler(server_, nullptr, onHttp, this, nullptr);
		soup_server_add_websocket_handler(server_, "/ws", nullptr, nullptr, onWebsocket, this, nullptr);
		soup_server_add_handler(server_, "/ws", onHttp, this, nullptr);
		const auto listenOptions = static_cast<SoupServerListenOptions>(
			SOUP_SERVER_LISTEN_HTTPS | SOUP_SERVER_LISTEN_IPV4_ONLY);
		if (!soup_server_listen_all(server_, options_.port, listenOptions, &error)) {
			std::cerr << "Cannot listen on TCP port " << options_.port << ": " << error->message << '\n';
			g_error_free(error);
			return 1;
		}
		const guint interrupt = g_unix_signal_add(SIGINT, onSignal, this);
		const guint terminate = g_unix_signal_add(SIGTERM, onSignal, this);
		std::cout << "Streamux: https://0.0.0.0:" << options_.port
				  << "/ (HTTPS TCP / WebRTC UDP " << options_.port << ")\n" << std::flush;
		g_main_loop_run(loop_);
		g_source_remove(interrupt);
		g_source_remove(terminate);
		return 0;
	}

private:
	static void onHttp(SoupServer*, SoupServerMessage* message, const char* path,
					   GHashTable*, gpointer data) {
		auto* self = static_cast<Application*>(data);
		const char* method = soup_server_message_get_method(message);
		if (std::strcmp(path, "/ws") == 0) {
			if (self->session_) {
				soup_server_message_set_status(message, SOUP_STATUS_CONFLICT, nullptr);
				soup_server_message_set_response(message, "text/plain", SOUP_MEMORY_STATIC,
					"A listener is already connected.\n", 33);
			} else {
				// Only the built-in page's origin may initiate a browser session.
				const char* origin = soup_message_headers_get_one(soup_server_message_get_request_headers(message), "Origin");
				if (origin) {
					GError* error = nullptr;
					GUri* uri = g_uri_parse(origin, G_URI_FLAGS_NONE, &error);
					GUri* request = soup_server_message_get_uri(message);
					const bool same = uri && g_uri_get_host(uri) && g_uri_get_host(request)
						&& g_ascii_strcasecmp(g_uri_get_host(uri), g_uri_get_host(request)) == 0
						&& g_strcmp0(g_uri_get_scheme(uri), g_uri_get_scheme(request)) == 0
						&& g_uri_get_port(uri) == g_uri_get_port(request);
					if (uri) g_uri_unref(uri);
					g_clear_error(&error);
					if (!same) soup_server_message_set_status(message, SOUP_STATUS_FORBIDDEN, nullptr);
				}
			}
			return;
		}
		if (std::strcmp(path, "/") != 0) {
			soup_server_message_set_status(message, SOUP_STATUS_NOT_FOUND, nullptr);
			return;
		}
		if (std::strcmp(method, "GET") != 0 && std::strcmp(method, "HEAD") != 0) {
			soup_server_message_set_status(message, SOUP_STATUS_METHOD_NOT_ALLOWED, nullptr);
			soup_message_headers_replace(soup_server_message_get_response_headers(message), "Allow", "GET, HEAD");
			return;
		}
		soup_server_message_set_status(message, SOUP_STATUS_OK, nullptr);
		soup_message_headers_replace(soup_server_message_get_response_headers(message), "Cache-Control", "no-store");
		soup_message_headers_replace(soup_server_message_get_response_headers(message), "X-Content-Type-Options", "nosniff");
		soup_server_message_set_response(message, "text/html; charset=utf-8", SOUP_MEMORY_STATIC,
										playerHtml, sizeof(playerHtml) - 1);
	}

	static void onWebsocket(SoupServer*, SoupServerMessage*, const char* path,
							SoupWebsocketConnection* socket, gpointer data) {
		auto* self = static_cast<Application*>(data);
		if (self->session_ || std::strcmp(path, "/ws") != 0) {
			sendJson(socket, "error", "message", "A listener is already connected or the path is invalid");
			soup_websocket_connection_close(socket, SOUP_WEBSOCKET_CLOSE_POLICY_VIOLATION, "Session unavailable");
			return;
		}
		self->session_ = std::make_shared<Session>(self->options_, socket, [self] { self->session_.reset(); });
		std::cout << "Listener connected\n";
		self->session_->start();
	}

	static gboolean onSignal(gpointer data) {
		g_main_loop_quit(static_cast<Application*>(data)->loop_);
		return G_SOURCE_CONTINUE;
	}

	Options options_;
	GMainLoop* loop_;
	SoupServer* server_;
	std::shared_ptr<Session> session_;
};
} // namespace

int main(int argc, char** argv) {
	if (argc == 2 && std::strcmp(argv[1], "--help") == 0) { usage(std::cout); return 0; }
	Options options;
	if (!parseOptions(argc, argv, options)) { usage(std::cerr); return 2; }
	GError* error = nullptr;
	if (!gst_init_check(nullptr, nullptr, &error)) {
		std::cerr << "GStreamer initialization failed: " << error->message << '\n';
		g_error_free(error);
		return 1;
	}
	int result;
	{
		Application app(std::move(options));
		result = app.run();
	}
	gst_deinit();
	return result;
}

