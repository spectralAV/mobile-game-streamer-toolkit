#include "scrcpy-command.h"
#include "scrcpy-low-latency.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
}

namespace {

constexpr int kDeviceNameFieldLength = 64;
constexpr int kPacketHeaderSize = 12;
constexpr uint64_t kPacketFlagSession = UINT64_C(1) << 63;
constexpr uint64_t kPacketFlagConfig = UINT64_C(1) << 62;
constexpr uint64_t kPacketFlagKeyFrame = UINT64_C(1) << 61;
constexpr uint64_t kPacketPtsMask = kPacketFlagKeyFrame - 1;
constexpr uint32_t kCodecH264 = 0x68323634;
constexpr uint32_t kCodecRaw = 0x00726177;

bool require(bool cond, const char *msg) {
  if (!cond) {
    std::cerr << "FAIL: " << msg << "\n";
    return false;
  }
  return true;
}

void write_be32(uint8_t *dst, uint32_t v) {
  dst[0] = static_cast<uint8_t>((v >> 24) & 0xff);
  dst[1] = static_cast<uint8_t>((v >> 16) & 0xff);
  dst[2] = static_cast<uint8_t>((v >> 8) & 0xff);
  dst[3] = static_cast<uint8_t>(v & 0xff);
}

void write_be64(uint8_t *dst, uint64_t v) {
  write_be32(dst, static_cast<uint32_t>(v >> 32));
  write_be32(dst + 4, static_cast<uint32_t>(v & 0xffffffffu));
}

uint32_t read_be32(const uint8_t *src) {
  return (uint32_t(src[0]) << 24) | (uint32_t(src[1]) << 16) |
         (uint32_t(src[2]) << 8) | uint32_t(src[3]);
}

uint64_t read_be64(const uint8_t *src) {
  return (uint64_t(read_be32(src)) << 32) | uint64_t(read_be32(src + 4));
}

bool send_all(SOCKET s, const uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    int n = send(s, reinterpret_cast<const char *>(buf + off),
                 static_cast<int>(len - off), 0);
    if (n <= 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

bool recv_all(SOCKET s, uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    int n = recv(s, reinterpret_cast<char *>(buf + off),
                 static_cast<int>(len - off), 0);
    if (n <= 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

struct EncodedClip {
  std::vector<uint8_t> config_annexb;
  std::vector<std::pair<std::vector<uint8_t>, bool>> frames; // payload, keyframe
};

bool encode_synthetic_h264_clip(int width, int height, int frame_count,
                                uint8_t base_luma, EncodedClip &out) {
  const AVCodec *enc = avcodec_find_encoder_by_name("libx264");
  if (!enc) {
    enc = avcodec_find_encoder_by_name("libopenh264");
  }
  if (!enc) {
    enc = avcodec_find_encoder(AV_CODEC_ID_H264);
  }
  if (!enc) {
    return false;
  }

  AVCodecContext *ctx = avcodec_alloc_context3(enc);
  if (!ctx) {
    return false;
  }
  ctx->width = width;
  ctx->height = height;
  ctx->pix_fmt = AV_PIX_FMT_YUV420P;
  ctx->time_base = AVRational{1, 60};
  ctx->framerate = AVRational{60, 1};
  ctx->gop_size = 30;
  ctx->max_b_frames = 0;
  ctx->bit_rate = 800000;
  av_opt_set(ctx->priv_data, "preset", "ultrafast", 0);
  av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
  av_opt_set(ctx->priv_data, "repeat-headers", "1", 0);

  if (avcodec_open2(ctx, enc, nullptr) < 0) {
    avcodec_free_context(&ctx);
    return false;
  }

  AVFrame *frame = av_frame_alloc();
  frame->format = AV_PIX_FMT_YUV420P;
  frame->width = width;
  frame->height = height;
  if (av_frame_get_buffer(frame, 32) < 0) {
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
    return false;
  }

  AVPacket *pkt = av_packet_alloc();
  for (int i = 0; i < frame_count; ++i) {
    av_frame_make_writable(frame);
    const uint8_t y_val = static_cast<uint8_t>(base_luma + i * 6);
    for (int row = 0; row < height; ++row) {
      std::memset(frame->data[0] + row * frame->linesize[0], y_val, width);
    }
    for (int row = 0; row < height / 2; ++row) {
      std::memset(frame->data[1] + row * frame->linesize[1], 128, width / 2);
      std::memset(frame->data[2] + row * frame->linesize[2], 128, width / 2);
    }
    frame->pts = i;
    frame->pict_type = (i == 0) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

    if (avcodec_send_frame(ctx, frame) >= 0) {
      while (avcodec_receive_packet(ctx, pkt) == 0) {
        std::vector<uint8_t> bytes(pkt->data, pkt->data + pkt->size);
        out.frames.emplace_back(std::move(bytes),
                                (pkt->flags & AV_PKT_FLAG_KEY) != 0);
        av_packet_unref(pkt);
      }
    }
  }
  avcodec_send_frame(ctx, nullptr);
  while (avcodec_receive_packet(ctx, pkt) == 0) {
    std::vector<uint8_t> bytes(pkt->data, pkt->data + pkt->size);
    out.frames.emplace_back(std::move(bytes),
                            (pkt->flags & AV_PKT_FLAG_KEY) != 0);
    av_packet_unref(pkt);
  }

  av_packet_free(&pkt);
  av_frame_free(&frame);
  avcodec_free_context(&ctx);
  return !out.frames.empty();
}

bool send_scrcpy_session_header(SOCKET s, uint32_t w, uint32_t h) {
  std::array<uint8_t, kPacketHeaderSize> hdr = {};
  write_be64(hdr.data(), kPacketFlagSession);
  write_be32(hdr.data() + 4, w);
  write_be32(hdr.data() + 8, h);
  return send_all(s, hdr.data(), hdr.size());
}

bool send_scrcpy_packet(SOCKET s, uint64_t pts_flags,
                        const std::vector<uint8_t> &payload) {
  std::array<uint8_t, kPacketHeaderSize> hdr = {};
  write_be64(hdr.data(), pts_flags);
  write_be32(hdr.data() + 8, static_cast<uint32_t>(payload.size()));
  return send_all(s, hdr.data(), hdr.size()) &&
         send_all(s, payload.data(), payload.size());
}

} // namespace

int main() {
  WSADATA wsa = {};
  if (!require(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "WSAStartup")) {
    return 1;
  }

  EncodedClip landscape_clip;
  EncodedClip portrait_clip;
  if (!require(encode_synthetic_h264_clip(320, 240, 5, 90, landscape_clip),
               "encode 320x240 synthetic H.264 clip") ||
      !require(encode_synthetic_h264_clip(240, 320, 5, 160, portrait_clip),
               "encode 240x320 portrait synthetic H.264 clip")) {
    WSACleanup();
    return 1;
  }

  // Create localhost TCP listening socket (same loopback topology as scrcpy adb reverse)
  SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (!require(listener != INVALID_SOCKET, "create listen socket")) {
    WSACleanup();
    return 1;
  }

  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (!require(bind(listener, reinterpret_cast<sockaddr *>(&addr),
                    sizeof(addr)) == 0 &&
                   listen(listener, 4) == 0,
               "bind & listen loopback socket")) {
    closesocket(listener);
    WSACleanup();
    return 1;
  }
  int addr_len = sizeof(addr);
  getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &addr_len);
  const uint16_t port = ntohs(addr.sin_port);

  // Server thread sends scrcpy 4.1 video + audio streams over TCP loopback
  bool server_ok = false;
  std::thread server_thread([&]() {
    auto connect_peer = [&]() -> SOCKET {
      SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
      if (s == INVALID_SOCKET) {
        return INVALID_SOCKET;
      }
      sockaddr_in dst = {};
      dst.sin_family = AF_INET;
      dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      dst.sin_port = htons(port);
      if (connect(s, reinterpret_cast<sockaddr *>(&dst), sizeof(dst)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
      }
      return s;
    };

    SOCKET video = connect_peer();
    SOCKET audio = connect_peer();
    if (video == INVALID_SOCKET || audio == INVALID_SOCKET) {
      if (video != INVALID_SOCKET)
        closesocket(video);
      if (audio != INVALID_SOCKET)
        closesocket(audio);
      return;
    }

    // 1. 64-byte device metadata on video socket
    std::array<uint8_t, kDeviceNameFieldLength> dev_name = {};
    std::strncpy(reinterpret_cast<char *>(dev_name.data()),
                 "Pixel-9-Pro-Loopback", dev_name.size() - 1);
    bool ok = send_all(video, dev_name.data(), dev_name.size());

    // 2. 4-byte H.264 codec header
    uint8_t codec_hdr[4] = {};
    write_be32(codec_hdr, kCodecH264);
    ok = ok && send_all(video, codec_hdr, 4);

    // 3. Landscape 320x240 session + frames
    ok = ok && send_scrcpy_session_header(video, 320, 240);
    uint64_t pts_us = 100000;
    for (const auto &f : landscape_clip.frames) {
      const uint64_t flags = pts_us | (f.second ? kPacketFlagKeyFrame : 0);
      ok = ok && send_scrcpy_packet(video, flags, f.first);
      pts_us += 16667;
    }

    // 4. In-place orientation change -> Portrait 240x320 session + frames
    ok = ok && send_scrcpy_session_header(video, 240, 320);
    pts_us = 100000;
    for (const auto &f : portrait_clip.frames) {
      const uint64_t flags = pts_us | (f.second ? kPacketFlagKeyFrame : 0);
      ok = ok && send_scrcpy_packet(video, flags, f.first);
      pts_us += 16667;
    }

    // 5. Audio socket: RAW 48kHz stereo PCM packets
    uint8_t audio_codec_hdr[4] = {};
    write_be32(audio_codec_hdr, kCodecRaw);
    ok = ok && send_all(audio, audio_codec_hdr, 4);
    std::vector<uint8_t> pcm_chunk(960 * 2 * sizeof(int16_t), 0x12);
    for (int i = 0; i < 4; ++i) {
      ok = ok && send_scrcpy_packet(audio, 100000 + uint64_t(i) * 20000,
                                    pcm_chunk);
    }

    shutdown(video, SD_BOTH);
    shutdown(audio, SD_BOTH);
    closesocket(video);
    closesocket(audio);
    server_ok = ok;
  });

  SOCKET video_sock = accept(listener, nullptr, nullptr);
  SOCKET audio_sock = accept(listener, nullptr, nullptr);
  closesocket(listener);

  if (!require(video_sock != INVALID_SOCKET && audio_sock != INVALID_SOCKET,
               "accept loopback video and audio sockets")) {
    server_thread.join();
    WSACleanup();
    return 1;
  }

  // Verify scrcpy 4.1 video framing + live FFmpeg decode + orientation change
  std::array<uint8_t, kDeviceNameFieldLength> dev_name = {};
  uint8_t codec_buf[4] = {};
  if (!require(recv_all(video_sock, dev_name.data(), dev_name.size()) &&
                   std::string(reinterpret_cast<char *>(dev_name.data())) ==
                       "Pixel-9-Pro-Loopback" &&
                   recv_all(video_sock, codec_buf, 4) &&
                   read_be32(codec_buf) == kCodecH264,
               "receive scrcpy metadata and H.264 codec ID")) {
    return 1;
  }

  const AVCodec *dec = avcodec_find_decoder(AV_CODEC_ID_H264);
  if (!require(dec != nullptr, "find H.264 decoder")) {
    return 1;
  }

  auto open_decoder = [&](int w, int h) -> AVCodecContext * {
    AVCodecContext *c = avcodec_alloc_context3(dec);
    c->flags |= AV_CODEC_FLAG_LOW_DELAY;
    c->width = w;
    c->height = h;
    if (avcodec_open2(c, dec, nullptr) < 0) {
      avcodec_free_context(&c);
      return nullptr;
    }
    return c;
  };

  AVCodecContext *vctx = nullptr;
  AVFrame *frame = av_frame_alloc();
  AVPacket *pkt = av_packet_alloc();
  int landscape_decoded = 0;
  int portrait_decoded = 0;
  int session_resets = 0;
  LiveEdgeVideoPolicy policy;

  std::array<uint8_t, kPacketHeaderSize> hdr = {};
  while (recv_all(video_sock, hdr.data(), hdr.size())) {
    const uint64_t pts_flags = read_be64(hdr.data());
    if (pts_flags & kPacketFlagSession) {
      const uint32_t w = read_be32(hdr.data() + 4);
      const uint32_t h = read_be32(hdr.data() + 8);
      if (vctx) {
        avcodec_free_context(&vctx);
      }
      vctx = open_decoder(static_cast<int>(w), static_cast<int>(h));
      if (!require(vctx != nullptr, "recreate video decoder on session packet")) {
        return 1;
      }
      ++session_resets;
      policy = LiveEdgeVideoPolicy{};
      continue;
    }

    const uint32_t sz = read_be32(hdr.data() + 8);
    av_new_packet(pkt, static_cast<int>(sz));
    if (!recv_all(video_sock, pkt->data, sz)) {
      av_packet_unref(pkt);
      break;
    }
    if ((pts_flags & kPacketFlagConfig) == 0) {
      const LiveEdgeVideoAction action = policy.decide(0, 0.0);
      if (!require(action == LiveEdgeVideoAction::DecodeAndPresent,
                   "healthy loopback stream must DecodeAndPresent")) {
        return 1;
      }
      pkt->pts = static_cast<int64_t>(pts_flags & kPacketPtsMask);
      if (avcodec_send_packet(vctx, pkt) == 0) {
        while (avcodec_receive_frame(vctx, frame) == 0) {
          if (frame->width == 320 && frame->height == 240) {
            ++landscape_decoded;
          } else if (frame->width == 240 && frame->height == 320) {
            ++portrait_decoded;
          }
          av_frame_unref(frame);
        }
      }
    }
    av_packet_unref(pkt);
  }

  // Verify audio socket framing + RAW PCM decode + live-edge audio helper
  uint8_t audio_codec_buf[4] = {};
  if (!require(recv_all(audio_sock, audio_codec_buf, 4) &&
                   read_be32(audio_codec_buf) == kCodecRaw,
               "receive RAW audio codec ID")) {
    return 1;
  }
  const AVCodec *adec = avcodec_find_decoder(AV_CODEC_ID_PCM_S16LE);
  AVCodecContext *actx = avcodec_alloc_context3(adec);
  actx->sample_rate = 48000;
  actx->sample_fmt = AV_SAMPLE_FMT_S16;
  av_channel_layout_default(&actx->ch_layout, 2);
  if (!require(avcodec_open2(actx, adec, nullptr) == 0,
               "open PCM_S16LE audio decoder")) {
    return 1;
  }

  int audio_frames_decoded = 0;
  while (recv_all(audio_sock, hdr.data(), hdr.size())) {
    const uint64_t pts_flags = read_be64(hdr.data());
    const uint32_t sz = read_be32(hdr.data() + 8);
    const uint64_t audio_pts_us = pts_flags & kPacketPtsMask;
    if (!require(live_edge_audio_action(audio_pts_us, 100000, 0) ==
                     LiveEdgeAudioAction::Decode,
                 "in-sync audio packet must Decode")) {
      return 1;
    }
    av_new_packet(pkt, static_cast<int>(sz));
    if (!recv_all(audio_sock, pkt->data, sz)) {
      av_packet_unref(pkt);
      break;
    }
    pkt->pts = static_cast<int64_t>(audio_pts_us);
    if (avcodec_send_packet(actx, pkt) == 0) {
      while (avcodec_receive_frame(actx, frame) == 0) {
        if (frame->nb_samples == 960) {
          ++audio_frames_decoded;
        }
        av_frame_unref(frame);
      }
    }
    av_packet_unref(pkt);
  }

  closesocket(video_sock);
  closesocket(audio_sock);
  server_thread.join();

  av_packet_free(&pkt);
  av_frame_free(&frame);
  avcodec_free_context(&vctx);
  avcodec_free_context(&actx);
  WSACleanup();

  std::cout << "Loopback results: sessions=" << session_resets
            << " landscape_frames=" << landscape_decoded
            << " portrait_frames=" << portrait_decoded
            << " audio_frames=" << audio_frames_decoded << "\n";

  if (!require(server_ok, "loopback server completed cleanly") ||
      !require(session_resets == 2, "must process 2 sessions (orientation change)") ||
      !require(landscape_decoded == 5, "must decode all 5 landscape 320x240 frames") ||
      !require(portrait_decoded == 5, "must decode all 5 portrait 240x320 frames") ||
      !require(audio_frames_decoded == 4, "must decode all 4 stereo PCM audio frames")) {
    return 1;
  }

  std::cout << "PASS: scrcpy 4.1 loopback video/audio/orientation integration "
               "verified.\n";
  return 0;
}
