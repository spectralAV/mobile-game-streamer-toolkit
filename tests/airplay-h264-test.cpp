#include "airplay-h264.h"

#include <cstdlib>
#include <iostream>
#include <vector>

namespace {

void expect(bool condition, const char *description)
{
  if (condition) {
    return;
  }
  std::cerr << description << " failed\n";
  std::exit(1);
}

} // namespace

int main()
{
  // 1. Geometry validation
  expect(airplay_is_valid_video_geometry(1920, 1080),
         "standard 1080p geometry is valid");
  expect(airplay_is_valid_video_geometry(1170, 2532),
         "iPhone portrait geometry is valid");
  expect(!airplay_is_valid_video_geometry(0, 1080),
         "zero width is rejected");
  expect(!airplay_is_valid_video_geometry(1920, 0),
         "zero height is rejected");
  expect(!airplay_is_valid_video_geometry(-1, 1080),
         "negative dimensions are rejected");
  expect(!airplay_is_valid_video_geometry(8193, 1080),
         "dimensions exceeding 8192 are rejected");
  expect(airplay_is_valid_video_geometry(8192, 8192),
         "total pixels equal to 64MP is permitted");
  expect(!airplay_is_valid_video_geometry(8192, 8193),
         "dimensions exceeding 8192 are rejected");

  // 2. Audio frame validation
  expect(airplay_is_valid_audio_frame(44100, 2, 16, 480 * 4),
         "standard 44.1kHz stereo 16-bit PCM is valid");
  expect(airplay_is_valid_audio_frame(48000, 2, 16, 960 * 4),
         "standard 48kHz stereo 16-bit PCM is valid");
  expect(!airplay_is_valid_audio_frame(44100, 2, 16, 0),
         "empty audio data is rejected");
  expect(!airplay_is_valid_audio_frame(44100, 2, 16, 7),
         "unaligned audio byte length (7 bytes) is rejected");
  expect(!airplay_is_valid_audio_frame(44100, 2, 16, 5),
         "unaligned audio byte length (5 bytes) is rejected");
  expect(!airplay_is_valid_audio_frame(4000, 2, 16, 16),
         "sub-8kHz audio rate is rejected");
  expect(!airplay_is_valid_audio_frame(256000, 2, 16, 16),
         "excessive audio sample rate is rejected");
  expect(!airplay_is_valid_audio_frame(44100, 3, 16, 24),
         "unsupported channel count is rejected");

  // 3. SPS / PPS parameter set detection
  // NAL unit 7 (SPS): 0x67, NAL unit 8 (PPS): 0x68
  const uint8_t sps_pps_payload[] = {
      0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1f,
      0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x38, 0x80};
  expect(airplay_h264_contains_sps(sps_pps_payload, sizeof(sps_pps_payload)),
         "SPS is found in parameter set packet");
  expect(airplay_h264_contains_pps(sps_pps_payload, sizeof(sps_pps_payload)),
         "PPS is found in parameter set packet");
  expect(!airplay_h264_contains_idr(sps_pps_payload, sizeof(sps_pps_payload)),
         "No IDR in parameter set packet");
  expect(airplay_is_h264_parameter_set_only(sps_pps_payload,
                                           sizeof(sps_pps_payload)),
         "Parameter set only packet is recognized");

  // NAL unit 5 (IDR): 0x65
  const uint8_t idr_payload[] = {
      0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x80, 0x10, 0x20, 0x30};
  expect(airplay_h264_contains_idr(idr_payload, sizeof(idr_payload)),
         "IDR is found in keyframe packet");
  expect(!airplay_is_h264_parameter_set_only(idr_payload, sizeof(idr_payload)),
         "IDR packet is not parameter set only");

  // NAL unit 1 (non-IDR slice): 0x41
  const uint8_t non_idr_payload[] = {
      0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x12, 0x34};
  expect(!airplay_is_h264_parameter_set_only(non_idr_payload,
                                            sizeof(non_idr_payload)),
         "P-slice packet is not parameter set only");

  // Compound packet: SPS + PPS + IDR slice
  std::vector<uint8_t> compound_frame;
  compound_frame.insert(compound_frame.end(), sps_pps_payload,
                        sps_pps_payload + sizeof(sps_pps_payload));
  compound_frame.insert(compound_frame.end(), idr_payload,
                        idr_payload + sizeof(idr_payload));
  const std::vector<uint8_t> extracted =
      airplay_extract_sps_pps(compound_frame.data(), compound_frame.size());
  expect(extracted.size() == sizeof(sps_pps_payload),
         "airplay_extract_sps_pps extracts only SPS and PPS without slice data");
  expect(airplay_h264_contains_sps(extracted.data(), extracted.size()),
         "Extracted parameters contain SPS");
  expect(airplay_h264_contains_pps(extracted.data(), extracted.size()),
         "Extracted parameters contain PPS");
  expect(!airplay_h264_contains_idr(extracted.data(), extracted.size()),
         "Extracted parameters exclude IDR slice data");

  // 4. Packet preparation & SPS/PPS prepending
  const std::vector<uint8_t> cached_config(
      sps_pps_payload, sps_pps_payload + sizeof(sps_pps_payload));

  // IDR slice without SPS gets SPS/PPS prepended
  const std::vector<uint8_t> prep_idr = airplay_prepare_h264_packet(
      idr_payload, sizeof(idr_payload), 0, false, cached_config);
  expect(prep_idr.size() == sizeof(sps_pps_payload) + sizeof(idr_payload),
         "Prepared IDR packet contains prepended SPS/PPS");
  expect(airplay_h264_contains_sps(prep_idr.data(), prep_idr.size()),
         "Prepared packet contains SPS");
  expect(airplay_h264_contains_idr(prep_idr.data(), prep_idr.size()),
         "Prepared packet contains IDR");

  // Packet with in-band SPS is not double prepended
  const std::vector<uint8_t> prep_sps_pps = airplay_prepare_h264_packet(
      sps_pps_payload, sizeof(sps_pps_payload), 1, false, cached_config);
  expect(prep_sps_pps.size() == sizeof(sps_pps_payload),
         "Packet with in-band SPS is not duplicated");

  // P-slice packet without keyframe flag is not prepended
  const std::vector<uint8_t> prep_p = airplay_prepare_h264_packet(
      non_idr_payload, sizeof(non_idr_payload), 0, false, cached_config);
  expect(prep_p.size() == sizeof(non_idr_payload),
         "P-slice packet is unmodified");

  // P-slice packet when config_pending is true IS prepended
  const std::vector<uint8_t> prep_pending = airplay_prepare_h264_packet(
      non_idr_payload, sizeof(non_idr_payload), 0, true, cached_config);
  expect(prep_pending.size() ==
             sizeof(sps_pps_payload) + sizeof(non_idr_payload),
         "Pending config is prepended when requested");

  // 5. Codec auto-detection and HEVC (H.265) parameter set / IRAP handling
  // HEVC VPS (type 32: 0x40 0x01), SPS (type 33: 0x42 0x01), PPS (type 34: 0x44 0x01)
  const uint8_t hevc_params_payload[] = {
      0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff,
      0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc0, 0xf3, 0xc0};
  // HEVC IDR_W_RADL (type 19: 0x26 0x01)
  const uint8_t hevc_idr_payload[] = {
      0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xaf, 0x08, 0x10, 0x20};
  // HEVC TRAIL_R (type 1: 0x02 0x01)
  const uint8_t hevc_trail_payload[] = {
      0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0xd0, 0x11, 0x22};

  expect(airplay_detect_video_codec(sps_pps_payload, sizeof(sps_pps_payload)) ==
             AirPlayVideoCodec::H264,
         "H.264 SPS/PPS is detected as H.264");
  expect(airplay_detect_video_codec(hevc_params_payload,
                                    sizeof(hevc_params_payload)) ==
             AirPlayVideoCodec::Hevc,
         "HEVC VPS/SPS/PPS is detected as HEVC");
  expect(airplay_hevc_contains_vps(hevc_params_payload,
                                   sizeof(hevc_params_payload)),
         "HEVC VPS is detected");
  expect(airplay_hevc_contains_sps(hevc_params_payload,
                                   sizeof(hevc_params_payload)),
         "HEVC SPS is detected");
  expect(airplay_hevc_contains_pps(hevc_params_payload,
                                   sizeof(hevc_params_payload)),
         "HEVC PPS is detected");
  expect(!airplay_hevc_contains_irap(hevc_params_payload,
                                     sizeof(hevc_params_payload)),
         "HEVC VPS/SPS/PPS contains no IRAP slice");
  expect(airplay_is_hevc_parameter_set_only(hevc_params_payload,
                                            sizeof(hevc_params_payload)),
         "HEVC VPS/SPS/PPS packet is parameter-set only");
  expect(airplay_hevc_contains_irap(hevc_idr_payload, sizeof(hevc_idr_payload)),
         "HEVC IDR_W_RADL is recognized as IRAP keyframe");
  expect(!airplay_is_hevc_parameter_set_only(hevc_idr_payload,
                                             sizeof(hevc_idr_payload)),
         "HEVC IDR packet is not parameter-set only");
  expect(!airplay_hevc_contains_irap(hevc_trail_payload,
                                     sizeof(hevc_trail_payload)),
         "HEVC TRAIL_R slice is not IRAP");

  // Compound HEVC frame: VPS + SPS + PPS + IDR_W_RADL
  std::vector<uint8_t> hevc_compound;
  hevc_compound.insert(hevc_compound.end(), hevc_params_payload,
                       hevc_params_payload + sizeof(hevc_params_payload));
  hevc_compound.insert(hevc_compound.end(), hevc_idr_payload,
                       hevc_idr_payload + sizeof(hevc_idr_payload));
  const std::vector<uint8_t> extracted_hevc =
      airplay_extract_hevc_param_sets(hevc_compound.data(),
                                      hevc_compound.size());
  expect(extracted_hevc.size() == sizeof(hevc_params_payload),
         "airplay_extract_hevc_param_sets extracts only VPS/SPS/PPS");
  expect(!airplay_hevc_contains_irap(extracted_hevc.data(),
                                     extracted_hevc.size()),
         "Extracted HEVC parameter sets exclude IDR slice");

  const std::vector<uint8_t> prep_hevc_idr = airplay_prepare_video_packet(
      hevc_idr_payload, sizeof(hevc_idr_payload), 0, false, extracted_hevc,
      AirPlayVideoCodec::Hevc);
  expect(prep_hevc_idr.size() ==
             sizeof(hevc_params_payload) + sizeof(hevc_idr_payload),
         "HEVC IDR keyframe gets cached VPS/SPS/PPS prepended");

  const std::vector<uint8_t> prep_hevc_trail = airplay_prepare_video_packet(
      hevc_trail_payload, sizeof(hevc_trail_payload), 0, false, extracted_hevc,
      AirPlayVideoCodec::Hevc);
  expect(prep_hevc_trail.size() == sizeof(hevc_trail_payload),
         "HEVC TRAIL_R slice without pending config is unmodified");

  std::cout << "All airplay-h264/hevc tests passed.\n";
  return 0;
}
