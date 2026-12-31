#include "stream_manager.hpp"
#include "url_credentials.hpp"
#include <nlohmann/json.hpp>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cinttypes>  // for PRId64
#include <algorithm>
#include <sstream>

extern "C" {
#include <libavutil/base64.h>  // for av_base64_encode
}

StreamManager::StreamManager() 
    : host_api_(nullptr), host_ctx_(nullptr), global_hw_decode_(false), 
      default_transport_("tcp"), preferred_hw_type_(AV_HWDEVICE_TYPE_NONE),
      gen_(rd_()), jitter_dist_(-200, 200) {
}

StreamManager::~StreamManager() {
    stop_all_streams();
}

bool StreamManager::initialize(zm_host_api_t* host_api, void* host_ctx, const char* json_config) {
    host_api_ = host_api;
    host_ctx_ = host_ctx;
    
    log(ZM_LOG_INFO, "Initializing multi-stream RTSP capture manager");
    
    // Parse configuration
    if (!parse_configuration(json_config)) {
        log(ZM_LOG_ERROR, "Failed to parse configuration");
        return false;
    }
    
    // Determine preferred hardware acceleration
#if defined(__APPLE__)
    preferred_hw_type_ = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
#elif defined(__linux__)
    preferred_hw_type_ = AV_HWDEVICE_TYPE_VAAPI;
#else
    preferred_hw_type_ = AV_HWDEVICE_TYPE_NONE;
#endif
    
    log(ZM_LOG_INFO, "Multi-stream RTSP manager initialized with %zu streams", stream_configs_.size());
    return true;
}

// Config: either a single stream object {"url":..., ...} or {"streams":[{...}, ...]}.
// Per stream: url (required), stream_id (default: position), transport ("tcp"),
// hw_decode, max_retry_attempts (-1 = forever), read_timeout_ms (10000),
// forward_audio (true), username / password (joined to the URL only at open
// time; zm-api passes them separately so they are never in a logged URL).
bool StreamManager::parse_configuration(const char* json_config) {
    if (!json_config) {
        log(ZM_LOG_ERROR, "No configuration provided");
        return false;
    }
    nlohmann::json root = nlohmann::json::parse(json_config, nullptr, /*allow_exceptions=*/false);
    if (!root.is_object()) {
        log(ZM_LOG_ERROR, "Configuration is not a JSON object");
        return false;
    }

    std::vector<nlohmann::json> entries;
    if (root.contains("streams") && root["streams"].is_array()) {
        for (const auto& s : root["streams"]) entries.push_back(s);
    } else {
        entries.push_back(root);  // single-stream form
    }

    uint32_t position = 0;
    for (const auto& s : entries) {
        const uint32_t pos = position++;
        if (!s.is_object() || !s.contains("url") || !s["url"].is_string()) {
            log(ZM_LOG_WARN, "Skipping stream entry %u without a url", pos);
            continue;
        }
        StreamConfig config;
        config.url = s["url"].get<std::string>();
        config.stream_id = pos;
        if (s.contains("stream_id") && s["stream_id"].is_number_integer() && s["stream_id"].get<int64_t>() >= 0)
            config.stream_id = static_cast<uint32_t>(s["stream_id"].get<int64_t>());
        config.transport = s.value("transport", default_transport_);
        config.hw_decode = s.value("hw_decode", global_hw_decode_);
        config.max_retry_attempts = s.value("max_retry_attempts", config.max_retry_attempts);
        config.retry_delay_ms = s.value("retry_delay_ms", config.retry_delay_ms);
        config.read_timeout_ms = std::max(100, s.value("read_timeout_ms", config.read_timeout_ms));
        config.forward_audio = s.value("forward_audio", config.forward_audio);
        config.username = s.value("username", std::string());
        config.password = s.value("password", std::string());
        if (config.url.empty()) continue;

        stream_configs_[config.stream_id] = config;
        log(ZM_LOG_INFO, "Added stream %u: %s (transport: %s, hw_decode: %s, retries: %d, credentials: %s)",
            config.stream_id, zm::capture::redact(config.url).c_str(), config.transport.c_str(),
            config.hw_decode ? "true" : "false", config.max_retry_attempts,
            (!config.username.empty() || zm::capture::userinfo_end(config.url) != std::string::npos) ? "yes" : "no");
    }
    return !stream_configs_.empty();
}

bool StreamManager::start_all_streams() {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    
    log(ZM_LOG_INFO, "Starting %zu RTSP streams", stream_configs_.size());
    
    bool all_started = true;
    for (const auto& [stream_id, config] : stream_configs_) {
        if (!setup_stream(stream_id)) {
            log(ZM_LOG_ERROR, "Failed to setup stream %u", stream_id);
            all_started = false;
            continue;
        }
        
        auto& state = stream_states_[stream_id];
        state->running = true;
        state->capture_thread = std::thread(&StreamManager::capture_loop, this, stream_id);
        
        log(ZM_LOG_INFO, "Started capture thread for stream %u", stream_id);
    }
    
    return all_started;
}

void StreamManager::stop_all_streams() {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    
    log(ZM_LOG_INFO, "Stopping all RTSP streams");
    
    // Signal all threads to stop
    for (auto& [stream_id, state] : stream_states_) {
        state->running = false;
    }
    
    // Wait for all threads to finish
    for (auto& [stream_id, state] : stream_states_) {
        if (state->capture_thread.joinable()) {
            state->capture_thread.join();
        }
        cleanup_stream(stream_id);
    }
    
    stream_states_.clear();
    log(ZM_LOG_INFO, "All streams stopped");
}

bool StreamManager::setup_stream(uint32_t stream_id) {
    auto config_it = stream_configs_.find(stream_id);
    if (config_it == stream_configs_.end()) {
        log(ZM_LOG_ERROR, "No configuration found for stream %u", stream_id);
        return false;
    }
    
    auto state = std::make_unique<StreamState>();
    state->stream_id = stream_id;
    state->timeline = zm::capture::PtsTimeline(epoch_us_);
    state->start_time = std::chrono::steady_clock::now();
    
    stream_states_[stream_id] = std::move(state);
    
    log_stream(stream_id, ZM_LOG_INFO, "Stream setup completed");
    return true;
}

void StreamManager::cleanup_stream(uint32_t stream_id) {
    auto state_it = stream_states_.find(stream_id);
    if (state_it == stream_states_.end()) return;
    
    auto& state = state_it->second;
    
    if (state->packet) {
        av_packet_free(&state->packet);
    }
    
    if (state->codec_ctx) {
        avcodec_free_context(&state->codec_ctx);
    }
    
    close_input(state.get());
    
    if (state->hw_device_ctx) {
        av_buffer_unref((AVBufferRef**)&state->hw_device_ctx);
    }
    
    log_stream(stream_id, ZM_LOG_INFO, "Stream cleanup completed");
}

void StreamManager::capture_loop(uint32_t stream_id) {
    auto config_it = stream_configs_.find(stream_id);
    auto state_it = stream_states_.find(stream_id);
    
    if (config_it == stream_configs_.end() || state_it == stream_states_.end()) {
        log(ZM_LOG_ERROR, "Invalid stream configuration for stream %u", stream_id);
        return;
    }
    
    const auto& config = config_it->second;
    auto& state = state_it->second;
    state->policy = zm::capture::ReconnectPolicy(config.max_retry_attempts);
    auto now_ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    };

    log_stream(stream_id, ZM_LOG_INFO, "Starting capture loop for %s", zm::capture::redact(config.url).c_str());

    while (state->running) {
        // Try to connect if not connected
        if (!state->connected) {
            state->last_attempt_time = std::chrono::steady_clock::now();

            if (connect_stream(state.get(), config)) {
                state->connected = true;
                state->retry_count = 0;
                for (const auto& ev : state->policy.on_connected()) publish_health(stream_id, ev);
                log_stream(stream_id, ZM_LOG_INFO, "Connected successfully");
            } else if (!state->running) {
                break;   // stop() interrupted the connect; the camera didn't fail
            } else {
                // A 401/403 from the camera goes on the slow auth track so a wrong
                // password doesn't lock the camera account (reconnect_policy.hpp).
                const bool auth = state->last_error == AVERROR_HTTP_UNAUTHORIZED ||
                                  state->last_error == AVERROR_HTTP_FORBIDDEN;
                auto decision = state->policy.on_connect_failed(auth, now_ms());
                state->retry_count = state->policy.attempts();
                for (const auto& ev : decision.events) publish_health(stream_id, ev, state->last_error);
                if (decision.give_up) {
                    log_stream(stream_id, ZM_LOG_ERROR, "Max retry attempts reached, stopping stream");
                    break;
                }
                // Jitter spreads reconnects when many cameras fail together; the auth
                // track's minute-scale delays don't need it.
                int64_t delay_ms = decision.delay_ms + (auth ? 0 : jitter_dist_(gen_));
                delay_ms = std::max<int64_t>(delay_ms, MIN_RECONNECT_DELAY_MS);
                log_stream(stream_id, auth ? ZM_LOG_ERROR : ZM_LOG_WARN,
                           "%s, retrying in %lld ms (attempt %d)",
                           auth ? "Camera rejected the credentials" : "Connection failed",
                           static_cast<long long>(delay_ms), state->retry_count);
                sleep_while_running(state.get(), delay_ms);
                continue;
            }
        }
        
        // Read and process frames
        if (state->connected && state->fmt_ctx) {
            // The deadline moves on with every video packet, so a camera that only
            // sends sound counts as lost too.
            int ret = timed_out(state.get()) ? AVERROR(ETIMEDOUT)
                                             : av_read_frame(state->fmt_ctx, state->packet);
            if (ret < 0 && !state->running) break;
            if (timed_out(state.get())) {
                // Also when it returns a packet: FFmpeg first hands out what its parser
                // held, which would look like a live picture and restart the deadline.
                if (ret >= 0) av_packet_unref(state->packet);
                ret = AVERROR(ETIMEDOUT);
            }
            
            if (ret >= 0) {
                if (state->packet->stream_index == state->video_stream_index) {
                    allow(state.get(), config.read_timeout_ms);
                    process_and_publish_frame(state.get(), config);
                    state->frames_captured++;
                    // Release the packet's refcounted buffer here rather than inside
                    // process_and_publish_frame, so every early return in there is
                    // covered too. Without this every video packet leaked its buffer
                    // (measured ~40 MB/min per 4K camera, 2026-06-27).
                    av_packet_unref(state->packet);
                } else if (config.forward_audio &&
                           state->packet->stream_index == state->audio_stream_index) {
                    publish_audio_packet(state.get(), config);
                } else {
                    // Other (e.g. data/subtitle) packet - discard
                    av_packet_unref(state->packet);
                }
            } else {
                if (ret == AVERROR_EOF) {
                    log_stream(stream_id, ZM_LOG_INFO, "End of stream reached");
                    for (const auto& ev : state->policy.on_stream_dropped(now_ms())) publish_health(stream_id, ev, ret);
                    handle_stream_disconnect(stream_id);
                } else if (ret == AVERROR(EAGAIN)) {
                    // Temporary unavailability - just wait a bit and continue
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                } else {
                    char err_buf[AV_ERROR_MAX_STRING_SIZE];
                    av_strerror(ret, err_buf, sizeof(err_buf));
                    log_stream(stream_id, ZM_LOG_WARN, "Error reading frame: %s", err_buf);
                    
                    // Publish reconnection event
                    char json_event[256];
                    snprintf(json_event, sizeof(json_event), 
                            "{\"event\":\"StreamReconnecting\",\"stream_id\":%u}", stream_id);
                    if (host_api_ && host_api_->publish_evt) {
                        host_api_->publish_evt(host_ctx_, json_event);
                    }
                    for (const auto& ev : state->policy.on_stream_dropped(now_ms())) publish_health(stream_id, ev, ret);
                    handle_stream_disconnect(stream_id);
                }
            }
        } else {
            // Not connected - wait before next connection attempt
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        // No delay after a packet: av_read_frame blocks until data arrives (or the
        // socket timeout), so a sleep here only added latency and wake-ups.
    }
    
    log_stream(stream_id, ZM_LOG_INFO, "Capture loop ended");
}

bool StreamManager::connect_stream(StreamState* state, const StreamConfig& config) {
    // Cleanup any existing connection
    close_input(state);
    
    if (state->codec_ctx) {
        avcodec_free_context(&state->codec_ctx);
        state->codec_ctx = nullptr;
    }
    
    // Allocate format context
    state->fmt_ctx = avformat_alloc_context();
    if (!state->fmt_ctx) {
        log_stream(state->stream_id, ZM_LOG_ERROR, "Failed to allocate format context");
        return false;
    }
    
    state->fmt_ctx->interrupt_callback = {&StreamManager::interrupted, state};

    // Set RTSP options for low latency and reliability
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "rtsp_transport", config.transport.c_str(), 0);
    av_dict_set(&opts, "rtsp_flags", "prefer_tcp", 0);
    av_dict_set(&opts, "max_delay", "500000", 0);        // 500ms max delay
    // Not fflags=nobuffer: it discards what avformat_find_stream_info reads, which is
    // the camera's opening keyframe and up to 5 s of video.
    av_dict_set(&opts, "reconnect", "1", 0);             // Auto reconnect
    av_dict_set(&opts, "reconnect_streamed", "1", 0);    // Auto reconnect for streamed media
    av_dict_set(&opts, "reconnect_delay_max", "5", 0);   // Max 5 seconds between reconnection attempts
    
    // Open input
    // The only place credentials meet the URL; the joined string is not logged.
    const std::string open_url = zm::capture::with_credentials(config.url, config.username, config.password);
    allow(state, config.read_timeout_ms);
    int ret = avformat_open_input(&state->fmt_ctx, open_url.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (ret < 0 && timed_out(state)) ret = AVERROR(ETIMEDOUT);
    
    state->last_error = ret;
    if (ret < 0) {
        char err_buf[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, err_buf, sizeof(err_buf));
        log_stream(state->stream_id, ZM_LOG_ERROR, "Failed to open RTSP stream: %s", err_buf);
        return false;
    }

    const int64_t playing_since = av_gettime_relative();

    // Find stream info
    // On top of the timeout, the 5 s FFmpeg may spend looking at the stream.
    allow(state, config.read_timeout_ms + 5000LL);
    ret = avformat_find_stream_info(state->fmt_ctx, nullptr);
    if (timed_out(state)) ret = AVERROR(ETIMEDOUT);
    state->last_error = ret;
    if (ret < 0) {
        char err_buf[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, err_buf, sizeof(err_buf));
        log_stream(state->stream_id, ZM_LOG_ERROR, "Failed to find stream info: %s", err_buf);
        return false;
    }
    
    // Count streams and find the first video + first audio stream
    int video_count = 0, audio_count = 0;
    state->video_stream_index = -1;
    state->audio_stream_index = -1;
    for (unsigned int i = 0; i < state->fmt_ctx->nb_streams; i++) {
        AVMediaType type = state->fmt_ctx->streams[i]->codecpar->codec_type;
        if (type == AVMEDIA_TYPE_VIDEO) {
            video_count++;
            if (state->video_stream_index == -1) {
                state->video_stream_index = i;
            }
        } else if (type == AVMEDIA_TYPE_AUDIO) {
            audio_count++;
            if (state->audio_stream_index == -1) {
                state->audio_stream_index = i;
            }
        }
    }
    
    if (state->video_stream_index == -1) {
        log_stream(state->stream_id, ZM_LOG_ERROR, "No video stream found");
        return false;
    }
    
    log_stream(state->stream_id, ZM_LOG_INFO, "Found %d video, %d audio streams", video_count, audio_count);
    
    // Setup decoder
    AVStream* video_stream = state->fmt_ctx->streams[state->video_stream_index];
    const AVCodec* codec = avcodec_find_decoder(video_stream->codecpar->codec_id);
    if (!codec) {
        log_stream(state->stream_id, ZM_LOG_ERROR, "Decoder not found");
        return false;
    }
    
    state->codec_ctx = avcodec_alloc_context3(codec);
    if (!state->codec_ctx) {
        log_stream(state->stream_id, ZM_LOG_ERROR, "Failed to allocate codec context");
        return false;
    }
    
    ret = avcodec_parameters_to_context(state->codec_ctx, video_stream->codecpar);
    if (ret < 0) {
        log_stream(state->stream_id, ZM_LOG_ERROR, "Failed to copy codec parameters");
        return false;
    }
    
    // Setup hardware acceleration if requested
    if (config.hw_decode && preferred_hw_type_ != AV_HWDEVICE_TYPE_NONE) {
        init_hardware_acceleration(state, codec);
    }
    
    // Open codec
    ret = avcodec_open2(state->codec_ctx, codec, nullptr);
    if (ret < 0) {
        char err_buf[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, err_buf, sizeof(err_buf));
        log_stream(state->stream_id, ZM_LOG_ERROR, "Failed to open codec: %s", err_buf);
        return false;
    }
    
    // Allocate packet
    state->packet = av_packet_alloc();
    if (!state->packet) {
        log_stream(state->stream_id, ZM_LOG_ERROR, "Failed to allocate packet");
        return false;
    }
    
    state->timeline.on_connect(playing_since);
    allow(state, config.read_timeout_ms);

    const std::string shown_url = zm::capture::redact(config.url);
    log_stream(state->stream_id, ZM_LOG_INFO, "Successfully connected to %s", shown_url.c_str());

    // Publish connection event with stream info (redacted URL; JSON-escaped).
    nlohmann::json connected = {{"event", "StreamConnected"}, {"stream_id", config.stream_id},
                                {"url", shown_url}, {"video_streams", video_count},
                                {"audio_streams", audio_count}};
    if (host_api_ && host_api_->publish_evt) {
        host_api_->publish_evt(host_ctx_, connected.dump().c_str());
    }
    
    // Publish stream metadata with codec parameters (video, and audio if present)
    publish_stream_metadata(config.stream_id, video_stream->codecpar, "video");
    if (config.forward_audio && state->audio_stream_index >= 0) {
        publish_stream_metadata(config.stream_id,
                                state->fmt_ctx->streams[state->audio_stream_index]->codecpar,
                                "audio");
    }

    return true;
}

bool StreamManager::init_hardware_acceleration(StreamState* state, const AVCodec* codec) {
    // Check if codec supports hardware acceleration
    bool supported = false;
    for (int i = 0;; i++) {
        const AVCodecHWConfig* config = avcodec_get_hw_config(codec, i);
        if (!config) break;
        
        if (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX && 
            config->device_type == preferred_hw_type_) {
            supported = true;
            break;
        }
    }
    
    if (!supported) {
        log_stream(state->stream_id, ZM_LOG_INFO, "Hardware acceleration not supported for this codec");
        return false;
    }
    
    // Create hardware device context
    AVBufferRef* hw_device_ref = nullptr;
    int ret = av_hwdevice_ctx_create(&hw_device_ref, preferred_hw_type_, nullptr, nullptr, 0);
    if (ret < 0) {
        char err_buf[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, err_buf, sizeof(err_buf));
        log_stream(state->stream_id, ZM_LOG_WARN, "Failed to create hardware device: %s", err_buf);
        return false;
    }
    
    state->codec_ctx->hw_device_ctx = av_buffer_ref(hw_device_ref);
    state->hw_device_ctx = (AVHWDeviceContext*)hw_device_ref->data;
    
    const char* type_name = av_hwdevice_get_type_name(preferred_hw_type_);
    log_stream(state->stream_id, ZM_LOG_INFO, "Hardware acceleration enabled: %s", type_name);
    
    av_buffer_unref(&hw_device_ref);
    return true;
}

void StreamManager::publish_health(uint32_t stream_id, const zm::capture::HealthEvent& ev, int av_error) {
    if (!host_api_ || !host_api_->publish_evt) return;
    nlohmann::json j = {{"type", ev.type}, {"stream_id", stream_id}};
    if (ev.attempt > 0) j["attempt"] = ev.attempt;
    if (ev.retry_in_ms > 0) j["retry_in_sec"] = ev.retry_in_ms / 1000.0;
    if (av_error < 0) {
        char err_buf[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(av_error, err_buf, sizeof(err_buf));
        j["error"] = err_buf;   // FFmpeg's text for the code only; never contains the URL
    }
    host_api_->publish_evt(host_ctx_, j.dump().c_str());
}

void StreamManager::allow(StreamState* state, int64_t ms) {
    state->deadline_us.store(av_gettime_relative() + ms * 1000);
}

bool StreamManager::timed_out(const StreamState* state) {
    return av_gettime_relative() > state->deadline_us.load();
}

int StreamManager::interrupted(void* stream_state) {
    const auto* state = static_cast<const StreamState*>(stream_state);
    return timed_out(state) || (!state->running && !state->closing);
}

void StreamManager::close_input(StreamState* state) {
    if (!state->fmt_ctx) return;
    allow(state, 1000);
    state->closing = true;
    avformat_close_input(&state->fmt_ctx);
    state->closing = false;
}

void StreamManager::sleep_while_running(const StreamState* state, int64_t ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (state->running && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

void StreamManager::handle_stream_disconnect(uint32_t stream_id) {
    auto state_it = stream_states_.find(stream_id);
    if (state_it == stream_states_.end()) return;
    
    auto& state = state_it->second;
    state->connected = false;
    
    // Cleanup FFmpeg contexts
    if (state->codec_ctx) {
        avcodec_free_context(&state->codec_ctx);
        state->codec_ctx = nullptr;
    }
    
    close_input(state.get());
    
    if (state->packet) {
        av_packet_free(&state->packet);
        state->packet = nullptr;
    }
    
    // Publish disconnection event
    char json_event[512];
    snprintf(json_event, sizeof(json_event), 
            "{\"event\":\"StreamDisconnected\",\"stream_id\":%u}", stream_id);
    if (host_api_ && host_api_->publish_evt) {
        host_api_->publish_evt(host_ctx_, json_event);
    }
    
    log_stream(stream_id, ZM_LOG_INFO, "Stream disconnected, will attempt reconnection");
}

void StreamManager::process_and_publish_frame(StreamState* state, const StreamConfig& config) {
    if (!state->packet || !host_api_ || !host_api_->on_frame) {
        return;
    }
    
    // Validate packet data before processing
    if (!state->packet->data || state->packet->size <= 0) {
        log_stream(config.stream_id, ZM_LOG_WARN, "Skipping invalid packet: null data or zero size");
        return;
    }
    
    // Additional validation for reasonable packet size (prevent corruption)
    if (state->packet->size > 10 * 1024 * 1024) {  // 10MB max frame size
        log_stream(config.stream_id, ZM_LOG_WARN, "Skipping oversized packet: %d bytes", state->packet->size);
        return;
    }
    
    // Create frame header
    zm_frame_hdr_t hdr = {};
    hdr.stream_id = config.stream_id;
    hdr.hw_type = ZM_FRAME_COMPRESSED;  // Mark as compressed H.264 frame
    hdr.handle = reinterpret_cast<uint64_t>(state->packet->data);
    hdr.bytes = state->packet->size;
    hdr.flags = (state->packet->flags & AV_PKT_FLAG_KEY) ? 1 : 0;
    
    // Camera timestamp (DTS if there is no PTS) onto the time all streams share
    AVStream* stream = state->fmt_ctx->streams[state->video_stream_index];
    const int64_t raw = state->packet->pts != AV_NOPTS_VALUE ? state->packet->pts : state->packet->dts;
    hdr.pts_usec = static_cast<uint64_t>(
        raw != AV_NOPTS_VALUE && stream->time_base.den > 0
            ? state->timeline.map(zm::capture::PtsTimeline::Video,
                                  av_rescale_q(raw, stream->time_base, {1, 1000000}), av_gettime_relative())
            : state->timeline.map_missing(zm::capture::PtsTimeline::Video, av_gettime_relative()));
    
    // Validate the frame data by checking for common codec start patterns
    bool valid_frame = false;
    if (state->packet->size >= 4) {
        const uint8_t* data = state->packet->data;
        
        // Check for H.264 NAL unit start codes (0x00000001 or 0x000001)
        if ((data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x00 && data[3] == 0x01) ||
            (data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x01)) {
            valid_frame = true;
        }
        // Check for MPEG-4 start codes
        else if (data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x01) {
            valid_frame = true;
        }
        // For other codecs or if we can't detect pattern, assume valid
        // (this is conservative - better to pass questionable frames than drop good ones)
        else {
            valid_frame = true;
        }
    } else {
        // Very small packets are suspicious
        log_stream(config.stream_id, ZM_LOG_WARN, "Suspiciously small packet: %d bytes", state->packet->size);
        valid_frame = false;
    }
    
    if (!valid_frame) {
        log_stream(config.stream_id, ZM_LOG_WARN, "Dropping potentially corrupted frame");
        return;
    }
    
    // [header][payload] in the stream's reused buffer (no allocation once warm).
    std::vector<uint8_t>& frame_buf = state->frame_buf;
    frame_buf.resize(sizeof(zm_frame_hdr_t) + state->packet->size);
    std::memcpy(frame_buf.data(), &hdr, sizeof(zm_frame_hdr_t));
    std::memcpy(frame_buf.data() + sizeof(zm_frame_hdr_t), state->packet->data, state->packet->size);
    
    // Debug logging for keyframes and periodic updates
    if (hdr.flags & 1) {
        log_stream(config.stream_id, ZM_LOG_DEBUG, "Publishing keyframe: size=%u, pts=%" PRId64, 
                   hdr.bytes, hdr.pts_usec);
    } else {
        if (state->frames_captured % 300 == 0) {
            log_stream(config.stream_id, ZM_LOG_DEBUG, "Progress: captured %d frames", 
                       static_cast<int>(state->frames_captured));
        }
    }
    
    // Publish validated frame to pipeline
    host_api_->on_frame(host_ctx_, frame_buf.data(), frame_buf.size());
}

void StreamManager::publish_audio_packet(StreamState* state, const StreamConfig& config) {
    if (!state->packet || !host_api_ || !host_api_->on_frame) {
        if (state->packet) av_packet_unref(state->packet);
        return;
    }
    AVStream* astream = state->fmt_ctx->streams[state->audio_stream_index];
    zm_frame_hdr_t hdr{};
    hdr.stream_id = config.stream_id;
    hdr.hw_type = ZM_FRAME_COMPRESSED_AUDIO;
    hdr.handle = reinterpret_cast<uint64_t>(state->packet->data);
    hdr.bytes = state->packet->size;
    hdr.flags = 0;
    int64_t pts = (state->packet->pts != AV_NOPTS_VALUE) ? state->packet->pts : state->packet->dts;
    hdr.pts_usec = static_cast<uint64_t>(
        pts != AV_NOPTS_VALUE
            ? state->timeline.map(zm::capture::PtsTimeline::Audio,
                                  av_rescale_q(pts, astream->time_base, AVRational{1, 1000000}), av_gettime_relative())
            : state->timeline.map_missing(zm::capture::PtsTimeline::Audio, av_gettime_relative()));

    std::vector<uint8_t>& frame_buf = state->audio_frame_buf;
    frame_buf.resize(sizeof(zm_frame_hdr_t) + state->packet->size);
    memcpy(frame_buf.data(), &hdr, sizeof(zm_frame_hdr_t));
    memcpy(frame_buf.data() + sizeof(zm_frame_hdr_t), state->packet->data, state->packet->size);
    host_api_->on_frame(host_ctx_, frame_buf.data(), frame_buf.size());
    av_packet_unref(state->packet);
}

void StreamManager::publish_stream_metadata(uint32_t stream_id, const AVCodecParameters* codecpar,
                                            const char* media) {
    if (!host_api_ || !host_api_->publish_evt || !codecpar) {
        return;
    }

    // Base64-encode extradata if present
    std::string extradata_b64;
    if (codecpar->extradata && codecpar->extradata_size > 0) {
        int b64len = 4 * ((codecpar->extradata_size + 2) / 3) + 1;
        std::vector<char> b64buf(b64len);
        av_base64_encode(b64buf.data(), b64len, codecpar->extradata, codecpar->extradata_size);
        extradata_b64 = std::string(b64buf.data());
    }

    // Create StreamMetadata JSON event. "media" ("video"/"audio") lets the core
    // route this to a video or audio Hello; audio carries sample_rate/channels.
    // Built as a dynamic std::string (NOT a fixed snprintf buffer): HEVC/AV1
    // extradata base64 routinely exceeds a kilobyte, and a truncated buffer yields
    // invalid JSON that every consumer's json::parse silently rejects — losing the
    // codec id and extradata. base64 and integers need no JSON escaping.
    const std::string metadata_json =
        std::string("{\"event\":\"StreamMetadata\",\"media\":\"") + (media ? media : "video") + "\","
        + "\"stream_id\":" + std::to_string(stream_id) + ","
        + "\"streams\":" + std::to_string(stream_configs_.size()) + ","
        + "\"codec_id\":" + std::to_string(static_cast<int>(codecpar->codec_id)) + ","
        + "\"width\":" + std::to_string(codecpar->width) + ","
        + "\"height\":" + std::to_string(codecpar->height) + ","
        + "\"pix_fmt\":" + std::to_string(codecpar->format) + ","
        + "\"profile\":" + std::to_string(codecpar->profile) + ","
        + "\"level\":" + std::to_string(codecpar->level) + ","
        + "\"sample_rate\":" + std::to_string(codecpar->sample_rate) + ","
        + "\"channels\":" + std::to_string(codecpar->ch_layout.nb_channels) + ","
        + "\"extradata\":\"" + extradata_b64 + "\"}";

    host_api_->publish_evt(host_ctx_, metadata_json.c_str());

    log(ZM_LOG_INFO, "Published %s metadata for stream %u: codec=%s",
        media ? media : "video", stream_id,
        avcodec_get_name(static_cast<AVCodecID>(codecpar->codec_id)));
}

// Stream management methods
bool StreamManager::add_stream(const StreamConfig& config) {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    
    if (stream_configs_.find(config.stream_id) != stream_configs_.end()) {
        log(ZM_LOG_ERROR, "Stream ID %u already exists", config.stream_id);
        return false;
    }
    
    stream_configs_[config.stream_id] = config;
    log(ZM_LOG_INFO, "Added new stream %u: %s", config.stream_id, zm::capture::redact(config.url).c_str());
    
    return true;
}

bool StreamManager::remove_stream(uint32_t stream_id) {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    
    // Stop the stream if running
    auto state_it = stream_states_.find(stream_id);
    if (state_it != stream_states_.end()) {
        auto& state = state_it->second;
        state->running = false;
        
        if (state->capture_thread.joinable()) {
            state->capture_thread.join();
        }
        
        cleanup_stream(stream_id);
        stream_states_.erase(state_it);
    }
    
    // Remove configuration
    auto config_it = stream_configs_.find(stream_id);
    if (config_it != stream_configs_.end()) {
        stream_configs_.erase(config_it);
        log(ZM_LOG_INFO, "Removed stream %u", stream_id);
        return true;
    }
    
    return false;
}

// Status methods
size_t StreamManager::get_stream_count() const {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    return stream_configs_.size();
}

bool StreamManager::is_stream_connected(uint32_t stream_id) const {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    auto state_it = stream_states_.find(stream_id);
    return state_it != stream_states_.end() && state_it->second->connected;
}

std::vector<uint32_t> StreamManager::get_active_stream_ids() const {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    std::vector<uint32_t> ids;
    for (const auto& [stream_id, config] : stream_configs_) {
        ids.push_back(stream_id);
    }
    return ids;
}

std::vector<StreamManager::StreamStats> StreamManager::get_stream_statistics() const {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    std::vector<StreamStats> stats;
    
    for (const auto& [stream_id, config] : stream_configs_) {
        StreamStats stat = {};
        stat.stream_id = stream_id;
        
        auto state_it = stream_states_.find(stream_id);
        if (state_it != stream_states_.end()) {
            const auto& state = state_it->second;
            stat.connected = state->connected;
            stat.frames_captured = state->frames_captured;
            stat.packets_dropped = state->packets_dropped;
            stat.retry_count = state->retry_count;
            
            auto now = std::chrono::steady_clock::now();
            auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(now - state->start_time);
            stat.uptime_seconds = duration.count() / 1000.0;
        }
        
        stats.push_back(stat);
    }
    
    return stats;
}

// Logging methods
void StreamManager::log(zm_log_level_t level, const char* format, ...) {
    if (!host_api_ || !host_api_->log) return;
    
    char buffer[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    
    host_api_->log(host_ctx_, level, buffer);
}

void StreamManager::log_stream(uint32_t stream_id, zm_log_level_t level, const char* format, ...) {
    if (!host_api_ || !host_api_->log) return;
    
    char msg_buffer[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(msg_buffer, sizeof(msg_buffer), format, args);
    va_end(args);
    
    char full_buffer[1024];
    snprintf(full_buffer, sizeof(full_buffer), "[Stream %u] %s", stream_id, msg_buffer);
    
    host_api_->log(host_ctx_, level, full_buffer);
}
