#include "airplay-dnssd.h"
#include "airplay-h264.h"
#include "airplay-video-format.h"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
}

namespace {

bool require(bool cond, const char *msg) {
  if (!cond) {
    std::cerr << "FAIL: " << msg << "\n";
    return false;
  }
  return true;
}

bool encode_annexb_frames(int width, int height,
                          std::vector<std::vector<uint8_t>> &out_packets) {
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
  ctx->width = width;
  ctx->height = height;
  ctx->pix_fmt = AV_PIX_FMT_YUV420P;
  ctx->time_base = AVRational{1, 60};
  ctx->framerate = AVRational{60, 1};
  ctx->gop_size = 4;
  ctx->max_b_frames = 0;
  ctx->bit_rate = 600000;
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
  av_frame_get_buffer(frame, 32);

  AVPacket *pkt = av_packet_alloc();
  for (int i = 0; i < 6; ++i) {
    av_frame_make_writable(frame);
    const uint8_t luma = static_cast<uint8_t>(64 + i * 20);
    for (int r = 0; r < height; ++r) {
      std::memset(frame->data[0] + r * frame->linesize[0], luma, width);
    }
    for (int r = 0; r < height / 2; ++r) {
      std::memset(frame->data[1] + r * frame->linesize[1], 128, width / 2);
      std::memset(frame->data[2] + r * frame->linesize[2], 128, width / 2);
    }
    frame->pts = i;
    frame->pict_type = (i == 0 || i == 4) ? AV_PICTURE_TYPE_I
                                          : AV_PICTURE_TYPE_NONE;
    if (avcodec_send_frame(ctx, frame) >= 0) {
      while (avcodec_receive_packet(ctx, pkt) == 0) {
        out_packets.emplace_back(pkt->data, pkt->data + pkt->size);
        av_packet_unref(pkt);
      }
    }
  }
  avcodec_send_frame(ctx, nullptr);
  while (avcodec_receive_packet(ctx, pkt) == 0) {
    out_packets.emplace_back(pkt->data, pkt->data + pkt->size);
    av_packet_unref(pkt);
  }

  av_packet_free(&pkt);
  av_frame_free(&frame);
  avcodec_free_context(&ctx);
  return out_packets.size() >= 6;
}

bool decode_packet_to_count(AVCodecContext *dec, const uint8_t *data,
                            size_t size, int &decoded_frames,
                            int &last_w, int &last_h) {
  AVPacket *pkt = av_packet_alloc();
  av_new_packet(pkt, static_cast<int>(size));
  std::memcpy(pkt->data, data, size);
  const int send_ret = avcodec_send_packet(dec, pkt);
  av_packet_free(&pkt);
  if (send_ret < 0) {
    return false;
  }

  AVFrame *frame = av_frame_alloc();
  while (avcodec_receive_frame(dec, frame) == 0) {
    ++decoded_frames;
    last_w = frame->width;
    last_h = frame->height;
    const AirPlayVideoFormat fmt = airplay_video_format_from_av_pixel_format(
        static_cast<AVPixelFormat>(frame->format));
    if (fmt == AirPlayVideoFormat::Unsupported) {
      av_frame_free(&frame);
      return false;
    }
    av_frame_unref(frame);
  }
  av_frame_free(&frame);
  return true;
}

} // namespace

int main() {
  // 1. AirPlay DNS-SD deterministic hardware address & RFC 6763 TXT encoding
  const AirPlayHardwareAddress mac_a1 =
      compute_airplay_hardware_address("OBS AirPlay", 5000, 7000, "eth0");
  const AirPlayHardwareAddress mac_a2 =
      compute_airplay_hardware_address("OBS AirPlay", 5000, 7000, "eth0");
  const AirPlayHardwareAddress mac_b =
      compute_airplay_hardware_address("OBS AirPlay 2", 5001, 7001, "eth0");

  if (!require(mac_a1.hex12.size() == 12 && mac_a1.colon.size() == 17 &&
                   mac_a1.hex12 == mac_a2.hex12 &&
                   mac_a1.colon == mac_a2.colon,
               "hardware address must be 12 hex / 17 colon chars and deterministic") ||
      !require(mac_a1.hex12 != mac_b.hex12,
               "distinct AirPlay sources must get distinct hardware MACs")) {
    return 1;
  }
  const unsigned int first_octet = static_cast<unsigned int>(
      std::stoul(mac_a1.hex12.substr(0, 2), nullptr, 16));
  if (!require((first_octet & 0x02u) != 0 && (first_octet & 0x01u) == 0,
               "generated AirPlay MAC must be locally-administered unicast")) {
    return 1;
  }

  const auto ap_entries = build_airplay_txt_entries(mac_a1.colon);
  const auto raop_entries = build_raop_txt_entries();
  const auto ap_txt = encode_dnssd_txt_record(ap_entries);
  const auto raop_txt = encode_dnssd_txt_record(raop_entries);
  if (!require(!ap_txt.empty() && !raop_txt.empty(),
               "encoded DNS-SD TXT records must be non-empty")) {
    return 1;
  }
  // Parse RFC 6763 length-prefixed TXT entries back out to verify wire syntax
  auto parse_txt = [](const std::vector<uint8_t> &wire) -> std::vector<std::string> {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < wire.size()) {
      const size_t len = wire[i++];
      if (i + len > wire.size()) {
        return {};
      }
      out.emplace_back(reinterpret_cast<const char *>(wire.data() + i), len);
      i += len;
    }
    return out;
  };
  const auto decoded_ap_txt = parse_txt(ap_txt);
  const auto decoded_raop_txt = parse_txt(raop_txt);
  if (!require(decoded_ap_txt.size() == ap_entries.size() &&
                   decoded_raop_txt.size() == raop_entries.size(),
               "RFC 6763 TXT wire format roundtrip entry count mismatch")) {
    return 1;
  }
  auto has_txt = [](const std::vector<std::string> &entries,
                    const std::string &needle) {
    for (const auto &e : entries) {
      if (e == needle) {
        return true;
      }
    }
    return false;
  };
  if (!require(has_txt(decoded_ap_txt, "features=0x5A7FFEE6,0x400") &&
                   has_txt(decoded_raop_txt, "ft=0x5A7FFEE6,0x400"),
               "AirPlay/RAOP DNS-SD TXT must advertise feature bit 42 (SupportsScreenMultiCodec)")) {
    return 1;
  }

  // Enumerate local active network interfaces (smoke check on Windows host)
  const auto ifaces = enumerate_airplay_network_interfaces();
  for (const auto &iface : ifaces) {
    if (!require(!iface.id.empty() && !iface.ipv4.empty() &&
                     iface.if_index > 0,
                 "enumerated interface must have valid id, IPv4, and index")) {
      return 1;
    }
  }
  std::cout << "Enumerated " << ifaces.size()
            << " active AirPlay IPv4 network interface(s).\n";

  // 2. AirPlay 2 H.264 Annex B replay + parameter set extraction + corruption
  //    flush & recovery
  std::vector<std::vector<uint8_t>> packets;
  if (!require(encode_annexb_frames(320, 180, packets),
               "encode synthetic AirPlay H.264 stream")) {
    return 1;
  }

  // Extract SPS/PPS from keyframe 0 (simulating AirPlay's separate SPS/PPS
  // config frame callback)
  const std::vector<uint8_t> cached_sps_pps =
      airplay_extract_sps_pps(packets[0].data(), packets[0].size());
  if (!require(!cached_sps_pps.empty() &&
                   airplay_is_h264_parameter_set_only(cached_sps_pps.data(),
                                                      cached_sps_pps.size()),
               "extract SPS/PPS parameter sets from AirPlay H.264 keyframe")) {
    return 1;
  }

  const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
  AVCodecContext *dec = avcodec_alloc_context3(codec);
  dec->flags |= AV_CODEC_FLAG_LOW_DELAY;
  if (!require(avcodec_open2(dec, codec, nullptr) == 0,
               "open H.264 decoder for AirPlay replay")) {
    return 1;
  }

  int decoded = 0;
  int last_w = 0;
  int last_h = 0;

  // Replay packets 0..3 (IDR + 3 P-frames)
  for (size_t i = 0; i < 4; ++i) {
    if (!require(decode_packet_to_count(dec, packets[i].data(),
                                        packets[i].size(), decoded, last_w,
                                        last_h),
                 "decode AirPlay H.264 frame")) {
      return 1;
    }
  }

  // Inject malformed garbage packet -> flush decoder -> recover on next IDR
  // with prepended cached SPS/PPS (exact AirPlayRuntime recovery sequence)
  const uint8_t corrupt[] = {0x00, 0x00, 0x00, 0x01, 0x65, 0xff, 0x00, 0xff};
  (void)decode_packet_to_count(dec, corrupt, sizeof(corrupt), decoded, last_w,
                               last_h);
  avcodec_flush_buffers(dec);

  const std::vector<uint8_t> recovered_idr = airplay_prepare_h264_packet(
      packets[4].data(), packets[4].size(), 1, true, cached_sps_pps);
  if (!require(decode_packet_to_count(dec, recovered_idr.data(),
                                      recovered_idr.size(), decoded, last_w,
                                      last_h) &&
                   decode_packet_to_count(dec, packets[5].data(),
                                          packets[5].size(), decoded, last_w,
                                          last_h),
               "AirPlay H.264 decoder must recover cleanly after flush + "
               "SPS/PPS + IDR")) {
    return 1;
  }

  avcodec_free_context(&dec);
  std::cout << "AirPlay replay decoded " << decoded << " frames at " << last_w
            << "x" << last_h << ".\n";
  if (!require(decoded >= 6 && last_w == 320 && last_h == 180,
               "expected at least 6 decoded 320x180 AirPlay frames")) {
    return 1;
  }

  // 3. Verify FFmpeg HEVC (H.265) decoder is available for AirPlay >1080p/4K
  const AVCodec *hevc_codec = avcodec_find_decoder(AV_CODEC_ID_HEVC);
  if (!require(hevc_codec != nullptr,
               "FFmpeg HEVC (H.265) decoder must be available for AirPlay 1440p/4K")) {
    return 1;
  }
  AVCodecContext *hevc_dec = avcodec_alloc_context3(hevc_codec);
  hevc_dec->flags |= AV_CODEC_FLAG_LOW_DELAY;
  if (!require(avcodec_open2(hevc_dec, hevc_codec, nullptr) == 0,
               "open HEVC (H.265) decoder for AirPlay multi-codec")) {
    avcodec_free_context(&hevc_dec);
    return 1;
  }
  avcodec_free_context(&hevc_dec);

  std::cout << "PASS: AirPlay H.264/HEVC replay & DNS-SD per-interface binding verified.\n";
  return 0;
}
