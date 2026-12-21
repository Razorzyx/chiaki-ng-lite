// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/bitstream.h>

#include <string.h>

#include "vl_rbsp.h"

static bool skip_startcode(struct vl_vlc *vlc)
{
	vl_vlc_fillbits(vlc);
	for(unsigned i=0; i<64 && vl_vlc_bits_left(vlc)>=32; i++)
	{
		if (vl_vlc_peekbits(vlc, 32) == 1)
			break;
		vl_vlc_eatbits(vlc, 8);
		vl_vlc_fillbits(vlc);
	}
	if(vl_vlc_peekbits(vlc, 32) != 1)
		return false;
	vl_vlc_eatbits(vlc, 32);
	vl_vlc_fillbits(vlc);
	return true;
}

static bool header_h264(ChiakiBitstream *bitstream, uint8_t *data, unsigned size)
{
	struct vl_vlc vlc = {0};
	vl_vlc_init(&vlc, data, size);
	if(!skip_startcode(&vlc))
	{
		CHIAKI_LOGW(bitstream->log, "parse_sps_h264: No startcode found");
		return false;
	}

	vl_vlc_eatbits(&vlc, 1); // forbidden_zero_bit
	vl_vlc_eatbits(&vlc, 2); // nal_ref_idc
	unsigned nal_unit_type = vl_vlc_get_uimsbf(&vlc, 5);

	if(nal_unit_type != 7)
	{
		CHIAKI_LOGW(bitstream->log, "parse_sps_h264: Unexpected NAL unit type %u", nal_unit_type);
		return false;
	}

	struct vl_rbsp rbsp;
	vl_rbsp_init(&rbsp, &vlc, ~0);

	unsigned profile_idc = vl_rbsp_u(&rbsp, 8);

	vl_rbsp_u(&rbsp, 6); // constraint_set_flags
	vl_rbsp_u(&rbsp, 2); // reserved_zero_2bits
	vl_rbsp_u(&rbsp, 8); // level_idc

	vl_rbsp_ue(&rbsp); // seq_parameter_set_id

	if(profile_idc == 100 || profile_idc == 110 ||
		profile_idc == 122 || profile_idc == 244 || profile_idc == 44 ||
		profile_idc == 83 || profile_idc == 86 || profile_idc == 118 ||
		profile_idc == 128 || profile_idc == 138 || profile_idc == 139 ||
		profile_idc == 134 || profile_idc == 135)
	{
		if (vl_rbsp_ue(&rbsp) == 3) // chroma_format_idc
			vl_rbsp_u(&rbsp, 1); // separate_colour_plane_flag

		vl_rbsp_ue(&rbsp); // bit_depth_luma_minus8
		vl_rbsp_ue(&rbsp); // bit_depth_chroma_minus8
		vl_rbsp_u(&rbsp, 1); // qpprime_y_zero_transform_bypass_flag

		if (vl_rbsp_u(&rbsp, 1)) // seq_scaling_matrix_present_flag
			return false;
	}

	bitstream->h264.sps.log2_max_frame_num_minus4 = vl_rbsp_ue(&rbsp);
	if(bitstream->h264.sps.log2_max_frame_num_minus4 > 12)
	{
		CHIAKI_LOGW(bitstream->log, "parse_sps_h264: Unexpected log2_max_frame_num_minus4 value %u", bitstream->h264.sps.log2_max_frame_num_minus4);
		return false;
	}

	return true;
}

static bool header_h265(ChiakiBitstream *bitstream, uint8_t *data, unsigned size)
{
	struct vl_vlc vlc = {0};
	vl_vlc_init(&vlc, data, size);
sps_start:
	if(!skip_startcode(&vlc))
	{
		CHIAKI_LOGW(bitstream->log, "parse_sps_h265: No startcode found");
		return false;
	}

	vl_vlc_eatbits(&vlc, 1); // forbidden_zero_bit
	unsigned nal_unit_type = vl_vlc_get_uimsbf(&vlc, 6);
	vl_vlc_eatbits(&vlc, 6); // nuh_layer_id
	vl_vlc_eatbits(&vlc, 3); // nuh_temporal_id_plus1

	if(nal_unit_type == 32) // VPS
		goto sps_start;

	if(nal_unit_type != 33)
	{
		CHIAKI_LOGW(bitstream->log, "parse_sps_h265: Unexpected NAL unit type %u", nal_unit_type);
		return false;
	}

	struct vl_rbsp rbsp;
	vl_rbsp_init(&rbsp, &vlc, ~0);

	vl_rbsp_u(&rbsp, 4); // sps_video_parameter_set_id
	vl_rbsp_u(&rbsp, 3); // sps_max_sub_layers_minus1
	vl_rbsp_u(&rbsp, 1); // sps_temporal_id_nesting_flag

	vl_rbsp_u(&rbsp, 2); // general_profile_space
	vl_rbsp_u(&rbsp, 1); // general_tier_flag
	vl_rbsp_u(&rbsp, 5); // general_profile_idc
	vl_rbsp_u(&rbsp, 32); // general_profile_compatibility_flag[0-31]
	vl_rbsp_u(&rbsp, 1); // general_progressive_source_flag
	vl_rbsp_u(&rbsp, 1); // general_interlaced_source_flag
	vl_rbsp_u(&rbsp, 1); // general_non_packed_constraint_flag
	vl_rbsp_u(&rbsp, 1); // general_frame_only_constraint_flag
	vl_rbsp_u(&rbsp, 32); vl_rbsp_u(&rbsp, 11); // general_reserved_zero_43bits
	vl_rbsp_u(&rbsp, 1); // general_inbld_flag / general_reserved_zero_bit
	vl_rbsp_u(&rbsp, 8); // general_level_idc

	vl_rbsp_ue(&rbsp); // sps_seq_parameter_set_id
	if(vl_rbsp_ue(&rbsp) == 3) // chroma_format_idc
		vl_rbsp_u(&rbsp, 1); // separate_colour_plane_flag

	vl_rbsp_ue(&rbsp); // pic_width_in_luma_samples
	vl_rbsp_ue(&rbsp); // pic_height_in_luma_samples

	if(vl_rbsp_u(&rbsp, 1)) // conformance_window_flag
	{
		vl_rbsp_ue(&rbsp); // conf_win_left_offset
		vl_rbsp_ue(&rbsp); // conf_win_right_offset
		vl_rbsp_ue(&rbsp); // conf_win_top_offset
		vl_rbsp_ue(&rbsp); // conf_win_bottom_offset
	}

	vl_rbsp_ue(&rbsp); // bit_depth_luma_minus8
	vl_rbsp_ue(&rbsp); // bit_depth_chroma_minus8

	bitstream->h265.sps.log2_max_pic_order_cnt_lsb_minus4 = vl_rbsp_ue(&rbsp);
	if(bitstream->h265.sps.log2_max_pic_order_cnt_lsb_minus4 > 12)
	{
		CHIAKI_LOGW(bitstream->log, "parse_sps_h265: Unexpected log2_max_pic_order_cnt_lsb_minus4 value %u", bitstream->h265.sps.log2_max_pic_order_cnt_lsb_minus4);
		return false;
	}

	return true;
}

static bool slice_h264(ChiakiBitstream *bitstream, uint8_t *data, unsigned size, ChiakiBitstreamSlice *slice)
{
	struct vl_vlc vlc = {0};
	vl_vlc_init(&vlc, data, size);
	if(!skip_startcode(&vlc))
	{
		CHIAKI_LOGW(bitstream->log, "parse_slice_h264: No startcode found");
		return false;
	}

	vl_vlc_eatbits(&vlc, 1); // forbidden_zero_bit
	vl_vlc_eatbits(&vlc, 2); // nal_ref_idc
	unsigned nal_unit_type = vl_vlc_get_uimsbf(&vlc, 5);

	if(nal_unit_type != 1 && nal_unit_type != 5)
	{
		CHIAKI_LOGW(bitstream->log, "parse_slice_h264: Unexpected NAL unit type %u", nal_unit_type);
		return false;
	}

	struct vl_rbsp rbsp;
	vl_rbsp_init(&rbsp, &vlc, ~0);
	vl_rbsp_ue(&rbsp); // first_mb_in_slice

	switch(vl_rbsp_ue(&rbsp))
	{
		case 0:
		case 5:
			slice->slice_type = CHIAKI_BITSTREAM_SLICE_P;
			break;
		case 2:
		case 7:
			slice->slice_type = CHIAKI_BITSTREAM_SLICE_I;
			break;
		default:
			slice->slice_type = CHIAKI_BITSTREAM_SLICE_UNKNOWN;
			break;
	}

	if(nal_unit_type == 1)
	{
		slice->reference_frame = 0;
		vl_rbsp_ue(&rbsp); // pic_parameter_set_id
		vl_rbsp_u(&rbsp, bitstream->h264.sps.log2_max_frame_num_minus4 + 4); // frame_num
		if(vl_rbsp_u(&rbsp, 1)) // num_ref_idx_active_override_flag
			if(vl_rbsp_u(&rbsp, 1)) // num_ref_idx_active_override_flag
				vl_rbsp_ue(&rbsp); // num_ref_idx_l0_active_minus1
		if(vl_rbsp_u(&rbsp, 1)) // ref_pic_list_modification_flag_l0
		{
			unsigned i = 0;
			unsigned modification_of_pic_nums_idc = vl_rbsp_ue(&rbsp);
			while(i++<3)
			{
				if(modification_of_pic_nums_idc == 0)
					slice->reference_frame = vl_rbsp_ue(&rbsp); // abs_diff_pic_num_minus1
				else if(modification_of_pic_nums_idc < 3)
					vl_rbsp_ue(&rbsp); // abs_diff_pic_num_minus1 or long_term_pic_num
				else if(modification_of_pic_nums_idc == 3)
					return true;
				else
					break;
				modification_of_pic_nums_idc = vl_rbsp_ue(&rbsp);
			}
			CHIAKI_LOGW(bitstream->log, "parse_slice_h264: Failed to parse ref_pic_list_modification");
			return false;
		}
	}

	return true;
}

static bool slice_h265(ChiakiBitstream *bitstream, uint8_t *data, unsigned size, ChiakiBitstreamSlice *slice)
{
	struct vl_vlc vlc = {0};
	vl_vlc_init(&vlc, data, size);

	if(!skip_startcode(&vlc))
	{
		CHIAKI_LOGW(bitstream->log, "parse_slice_h265: No startcode found");
		return false;
	}

	vl_vlc_eatbits(&vlc, 1); // forbidden_zero_bit
	unsigned nal_unit_type = vl_vlc_get_uimsbf(&vlc, 6);
	vl_vlc_eatbits(&vlc, 6); // nuh_layer_id
	vl_vlc_eatbits(&vlc, 3); // nuh_temporal_id_plus1

	if(nal_unit_type != 1 && nal_unit_type != 20)
	{
		CHIAKI_LOGW(bitstream->log, "parse_slice_h265: Unexpected NAL unit type %u", nal_unit_type);
		return false;
	}

	struct vl_rbsp rbsp;
	vl_rbsp_init(&rbsp, &vlc, ~0);
	unsigned first_slice_segment_in_pic_flag = vl_rbsp_u(&rbsp, 1);
	if(nal_unit_type == 20)
		vl_rbsp_u(&rbsp, 1); // no_output_of_prior_pics_flag

	vl_rbsp_ue(&rbsp); // slice_pic_parameter_set_id
	if(!first_slice_segment_in_pic_flag)
		vl_rbsp_ue(&rbsp); // slice_segment_address

	switch(vl_rbsp_ue(&rbsp))
	{
		case 1:
			slice->slice_type = CHIAKI_BITSTREAM_SLICE_P;
			break;
		case 2:
			slice->slice_type = CHIAKI_BITSTREAM_SLICE_I;
			break;
		default:
			slice->slice_type = CHIAKI_BITSTREAM_SLICE_UNKNOWN;
			break;
	}

	if(nal_unit_type == 1)
	{
		slice->reference_frame = 0xff;
		vl_rbsp_u(&rbsp, bitstream->h265.sps.log2_max_pic_order_cnt_lsb_minus4 + 4); // slice_pic_order_cnt_lsb
		if(!vl_rbsp_u(&rbsp, 1)) // short_term_ref_pic_set_sps_flag
		{
			unsigned num_negative_pics = vl_rbsp_ue(&rbsp);
			if(num_negative_pics > 16)
			{
				CHIAKI_LOGW(bitstream->log, "parse_slice_h265: Unexpected num_negative_pics %u", num_negative_pics);
				return false;
			}
			vl_rbsp_ue(&rbsp); // num_positive_pics
			for(unsigned i=0; i<num_negative_pics; i++)
			{
				vl_rbsp_ue(&rbsp); // delta_poc_s0_minus1[i]
				if(vl_rbsp_u(&rbsp, 1)) // used_by_curr_pic_s0_flag[i]
				{
					slice->reference_frame = i;
					break;
				}
			}
		}
		if(slice->reference_frame == 0xff)
			CHIAKI_LOGV(bitstream->log, "parse_slice_h265: No ref frame found");
	}

	return true;
}

/**
 * Bounded RBSP readers for chiaki_bitstream_slice_type_peek().
 *
 * The plain vl_rbsp readers assume a complete, well-formed NAL unit: on
 * exhausted input vl_rbsp_ue() would spin on zero bits forever. The peek
 * runs on a possibly truncated prefix (the first frame unit of a frame
 * that FEC has not recovered yet), so every read checks the bits that
 * really remain and fails instead of reading past the buffer.
 */
static unsigned rbsp_bits_remaining(struct vl_rbsp *rbsp)
{
	// bits already loaded into the bit buffer plus bytes not loaded yet;
	// vl_vlc_bits_left() also counts the chained-buffer accounting field,
	// which overestimates for the single buffers used here
	return vl_vlc_valid_bits(&rbsp->nal) + (unsigned)(rbsp->nal.end - rbsp->nal.data) * 8;
}

static bool rbsp_u_bounded(struct vl_rbsp *rbsp, unsigned n, unsigned *out)
{
	if(n == 0)
	{
		*out = 0;
		return true;
	}
	vl_rbsp_fillbits(rbsp);
	if(rbsp_bits_remaining(rbsp) < n)
		return false;
	*out = vl_rbsp_u(rbsp, n);
	return true;
}

static bool rbsp_ue_bounded(struct vl_rbsp *rbsp, unsigned *out)
{
	unsigned bits = 0;
	vl_rbsp_fillbits(rbsp);
	while(true)
	{
		if(rbsp_bits_remaining(rbsp) < 1)
			return false;
		if(vl_vlc_get_uimsbf(&rbsp->nal, 1))
			break;
		if(++bits > 31)
			return false;
		vl_rbsp_fillbits(rbsp);
	}
	if(bits == 0)
	{
		*out = 0;
		return true;
	}
	unsigned suffix;
	if(!rbsp_u_bounded(rbsp, bits, &suffix))
		return false;
	*out = ((1u << bits) - 1) + suffix;
	return true;
}

/**
 * Find the startcode and position the VLC just behind it, like
 * skip_startcode() does for the full parser. Unlike skip_startcode(),
 * this scans the bytes directly with hard bounds: skip_startcode()
 * trusts vl_vlc_bits_left(), which overestimates the remaining bits
 * for single buffers and can eat past the end of a malformed buffer
 * (an assertion failure in debug builds). The peek must instead fail
 * cleanly on any doubt. Requires at least 4 bytes behind the startcode
 * so the NAL header reads below always have a full bit buffer.
 */
static bool slice_type_peek_init_vlc(uint8_t *data, unsigned size, struct vl_vlc *vlc)
{
	for(unsigned i=0; i<64 && i+8<=size; i++)
	{
		if(data[i] == 0 && data[i+1] == 0 && data[i+2] == 0 && data[i+3] == 1)
		{
			vl_vlc_init(vlc, data + i, size - i);
			vl_vlc_fillbits(vlc);
			vl_vlc_eatbits(vlc, 32); // startcode
			vl_vlc_fillbits(vlc);
			return true;
		}
	}
	return false;
}

/**
 * Acceptance must mirror slice_h264(): return true exactly for the slice
 * headers slice_h264() accepts (including its reference-list parsing),
 * so callers can treat a peeked type like a full parse. Keep the two in
 * sync when either changes.
 */
static bool slice_type_peek_h264(ChiakiBitstream *bitstream, uint8_t *data, unsigned size, ChiakiBitstreamSliceType *slice_type)
{
	struct vl_vlc vlc = {0};
	if(!slice_type_peek_init_vlc(data, size, &vlc))
		return false;

	vl_vlc_eatbits(&vlc, 1); // forbidden_zero_bit
	vl_vlc_eatbits(&vlc, 2); // nal_ref_idc
	unsigned nal_unit_type = vl_vlc_get_uimsbf(&vlc, 5);

	if(nal_unit_type != 1 && nal_unit_type != 5)
		return false;

	struct vl_rbsp rbsp;
	vl_rbsp_init(&rbsp, &vlc, ~0);
	unsigned value;
	if(!rbsp_ue_bounded(&rbsp, &value)) // first_mb_in_slice
		return false;

	if(!rbsp_ue_bounded(&rbsp, &value)) // slice_type
		return false;
	switch(value)
	{
		case 0:
		case 5:
			*slice_type = CHIAKI_BITSTREAM_SLICE_P;
			break;
		case 2:
		case 7:
			*slice_type = CHIAKI_BITSTREAM_SLICE_I;
			break;
		default:
			*slice_type = CHIAKI_BITSTREAM_SLICE_UNKNOWN;
			break;
	}

	if(nal_unit_type == 1)
	{
		if(!rbsp_ue_bounded(&rbsp, &value)) // pic_parameter_set_id
			return false;
		if(!rbsp_u_bounded(&rbsp, bitstream->h264.sps.log2_max_frame_num_minus4 + 4, &value)) // frame_num
			return false;
		if(!rbsp_u_bounded(&rbsp, 1, &value)) // num_ref_idx_active_override_flag
			return false;
		if(value)
		{
			if(!rbsp_u_bounded(&rbsp, 1, &value)) // num_ref_idx_active_override_flag
				return false;
			if(value)
			{
				if(!rbsp_ue_bounded(&rbsp, &value)) // num_ref_idx_l0_active_minus1
					return false;
			}
		}
		if(!rbsp_u_bounded(&rbsp, 1, &value)) // ref_pic_list_modification_flag_l0
			return false;
		if(value)
		{
			unsigned i = 0;
			unsigned modification_of_pic_nums_idc;
			if(!rbsp_ue_bounded(&rbsp, &modification_of_pic_nums_idc))
				return false;
			while(i++<3)
			{
				if(modification_of_pic_nums_idc == 0)
				{
					if(!rbsp_ue_bounded(&rbsp, &value)) // abs_diff_pic_num_minus1
						return false;
				}
				else if(modification_of_pic_nums_idc < 3)
				{
					if(!rbsp_ue_bounded(&rbsp, &value)) // abs_diff_pic_num_minus1 or long_term_pic_num
						return false;
				}
				else if(modification_of_pic_nums_idc == 3)
					return true;
				else
					break;
				if(!rbsp_ue_bounded(&rbsp, &modification_of_pic_nums_idc))
					return false;
			}
			return false;
		}
	}

	return true;
}

/**
 * Acceptance must mirror slice_h265(); see slice_type_peek_h264().
 */
static bool slice_type_peek_h265(ChiakiBitstream *bitstream, uint8_t *data, unsigned size, ChiakiBitstreamSliceType *slice_type)
{
	struct vl_vlc vlc = {0};
	if(!slice_type_peek_init_vlc(data, size, &vlc))
		return false;

	vl_vlc_eatbits(&vlc, 1); // forbidden_zero_bit
	unsigned nal_unit_type = vl_vlc_get_uimsbf(&vlc, 6);
	vl_vlc_eatbits(&vlc, 6); // nuh_layer_id
	vl_vlc_eatbits(&vlc, 3); // nuh_temporal_id_plus1

	if(nal_unit_type != 1 && nal_unit_type != 20)
		return false;

	struct vl_rbsp rbsp;
	vl_rbsp_init(&rbsp, &vlc, ~0);
	unsigned value;
	if(!rbsp_u_bounded(&rbsp, 1, &value)) // first_slice_segment_in_pic_flag
		return false;
	unsigned first_slice_segment_in_pic_flag = value;
	if(nal_unit_type == 20)
	{
		if(!rbsp_u_bounded(&rbsp, 1, &value)) // no_output_of_prior_pics_flag
			return false;
	}

	if(!rbsp_ue_bounded(&rbsp, &value)) // slice_pic_parameter_set_id
		return false;
	if(!first_slice_segment_in_pic_flag)
	{
		if(!rbsp_ue_bounded(&rbsp, &value)) // slice_segment_address
			return false;
	}

	if(!rbsp_ue_bounded(&rbsp, &value)) // slice_type
		return false;
	switch(value)
	{
		case 1:
			*slice_type = CHIAKI_BITSTREAM_SLICE_P;
			break;
		case 2:
			*slice_type = CHIAKI_BITSTREAM_SLICE_I;
			break;
		default:
			*slice_type = CHIAKI_BITSTREAM_SLICE_UNKNOWN;
			break;
	}

	if(nal_unit_type == 1)
	{
		if(!rbsp_u_bounded(&rbsp, bitstream->h265.sps.log2_max_pic_order_cnt_lsb_minus4 + 4, &value)) // slice_pic_order_cnt_lsb
			return false;
		if(!rbsp_u_bounded(&rbsp, 1, &value)) // short_term_ref_pic_set_sps_flag
			return false;
		if(!value)
		{
			unsigned num_negative_pics;
			if(!rbsp_ue_bounded(&rbsp, &num_negative_pics))
				return false;
			if(num_negative_pics > 16)
				return false;
			if(!rbsp_ue_bounded(&rbsp, &value)) // num_positive_pics
				return false;
			for(unsigned i=0; i<num_negative_pics; i++)
			{
				if(!rbsp_ue_bounded(&rbsp, &value)) // delta_poc_s0_minus1[i]
					return false;
				if(!rbsp_u_bounded(&rbsp, 1, &value)) // used_by_curr_pic_s0_flag[i]
					return false;
				if(value)
					break;
			}
		}
	}

	return true;
}

static bool slice_set_reference_frame_h265(ChiakiBitstream *bitstream, uint8_t *data, unsigned size, unsigned reference_frame)
{
	struct vl_vlc vlc = {0};
	vl_vlc_init(&vlc, data, size);
	if(!skip_startcode(&vlc))
	{
		CHIAKI_LOGW(bitstream->log, "slice_set_reference_frame_h265: No startcode found");
		return false;
	}

	vl_vlc_eatbits(&vlc, 1); // forbidden_zero_bit
	unsigned nal_unit_type = vl_vlc_get_uimsbf(&vlc, 6);
	vl_vlc_eatbits(&vlc, 6); // nuh_layer_id
	vl_vlc_eatbits(&vlc, 3); // nuh_temporal_id_plus1

	if(nal_unit_type != 1)
	{
		CHIAKI_LOGW(bitstream->log, "slice_set_reference_frame_h265: Unexpected NAL unit type %u", nal_unit_type);
		return false;
	}

	struct vl_rbsp rbsp;
	vl_rbsp_init(&rbsp, &vlc, ~0);
	unsigned first_slice_segment_in_pic_flag = vl_rbsp_u(&rbsp, 1);

	vl_rbsp_ue(&rbsp); // slice_pic_parameter_set_id
	if(!first_slice_segment_in_pic_flag)
		vl_rbsp_ue(&rbsp); // slice_segment_address

	if(vl_rbsp_ue(&rbsp) != 1)
	{
		CHIAKI_LOGW(bitstream->log, "slice_set_reference_frame_h265: Not P slice");
		return false;
	}

	vl_rbsp_u(&rbsp, bitstream->h265.sps.log2_max_pic_order_cnt_lsb_minus4 + 4); // slice_pic_order_cnt_lsb
	if(!vl_rbsp_u(&rbsp, 1)) // short_term_ref_pic_set_sps_flag
	{
		unsigned num_negative_pics = vl_rbsp_ue(&rbsp);
		if(num_negative_pics > 16)
		{
			CHIAKI_LOGW(bitstream->log, "slice_set_reference_frame_h265: Unexpected num_negative_pics %u", num_negative_pics);
			return false;
		}
		vl_rbsp_ue(&rbsp); // num_positive_pics
		for(unsigned i=0; i<num_negative_pics; i++)
		{
			vl_rbsp_ue(&rbsp); // delta_poc_s0_minus1[i]
			uint32_t *d = (uint32_t*)rbsp.nal.data;
			uint64_t hi = ntohl(d[-2]);
			uint64_t lo = ntohl(d[-1]);
			uint64_t buffer = lo | (hi << 32);
			uint64_t mask = (uint64_t)1 << (64 - 1 - (64 - (32 - rbsp.nal.invalid_bits)));
			if (i == reference_frame)
				buffer |= mask; // set 1
			else
				buffer &= ~mask; // set 0
			hi = htonl(buffer >> 32);
			lo = htonl(buffer & 0xffffffff);
			d[-2] = hi;
			d[-1] = lo;
			if (i == reference_frame)
				return true;
			vl_rbsp_u(&rbsp, 1); // used_by_curr_pic_s0_flag[i]
		}
	}

	return false;
}

void chiaki_bitstream_init(ChiakiBitstream *bitstream, ChiakiLog *log, ChiakiCodec codec)
{
	bitstream->log = log;
	bitstream->codec = codec;
}

bool chiaki_bitstream_header(ChiakiBitstream *bitstream, uint8_t *data, unsigned size)
{
	if(bitstream->codec == CHIAKI_CODEC_H264)
	{
		memset(&bitstream->h264, 0, sizeof(bitstream->h264));
		return header_h264(bitstream, data, size);
	}
	else
	{
		memset(&bitstream->h265, 0, sizeof(bitstream->h265));
		return header_h265(bitstream, data, size);
	}
}

bool chiaki_bitstream_slice(ChiakiBitstream *bitstream, uint8_t *data, unsigned size, ChiakiBitstreamSlice *slice)
{
	if(bitstream->codec == CHIAKI_CODEC_H264)
		return slice_h264(bitstream, data, size, slice);
	else
		return slice_h265(bitstream, data, size, slice);
}

bool chiaki_bitstream_slice_type_peek(ChiakiBitstream *bitstream, uint8_t *data, unsigned size, ChiakiBitstreamSliceType *slice_type)
{
	// a slice header needs at least a startcode, a NAL header and the
	// first Exp-Golomb fields; anything shorter is doubt, not a peek
	if(size < 8)
		return false;
	if(bitstream->codec == CHIAKI_CODEC_H264)
		return slice_type_peek_h264(bitstream, data, size, slice_type);
	else
		return slice_type_peek_h265(bitstream, data, size, slice_type);
}

bool chiaki_bitstream_slice_set_reference_frame(ChiakiBitstream *bitstream, uint8_t *data, unsigned size, unsigned reference_frame)
{
	if(bitstream->codec == CHIAKI_CODEC_H264)
		return false;
	else
		return slice_set_reference_frame_h265(bitstream, data, size, reference_frame);
}
