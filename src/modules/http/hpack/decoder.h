//==============================================================================
//
//  OvenMediaEngine
//
//  Created by Getroot
//  Copyright (c) 2022 AirenSoft. All rights reserved.
//
//==============================================================================
#pragma once

#include <limits>
#include <base/ovlibrary/ovlibrary.h>
#include "data_structure.h"
#include "table_connector.h"

namespace http
{
	// https://www.rfc-editor.org/rfc/rfc7541.html
	namespace hpack
	{
		class Decoder
		{
		public:
			// `max_dynamic_table_size` is the largest dynamic table size the peer may announce,
			// which is the last `SETTINGS_HEADER_TABLE_SIZE` this decoder side advertised (the default is no limit)
			explicit Decoder(size_t max_dynamic_table_size = std::numeric_limits<size_t>::max());

			// Fails when the decoded header list exceeds `max_list_size` bytes (0 means unlimited).
			// `list_size_exceeded` is set to true when that limit, not a malformed block, caused the failure.
			bool Decode(const std::shared_ptr<const ov::Data> &data, std::vector<HeaderField> &header_fields, size_t max_list_size = 0, bool *list_size_exceeded = nullptr);

		private:
			bool DecodeIndexedHeaderField(const std::shared_ptr<BitReader> &reader, std::vector<HeaderField> &header_fields) OV_REQUIRES(_decoder_lock);
			bool DecodeLiteralHeaderFieldWithIndexing(const std::shared_ptr<BitReader> &reader, std::vector<HeaderField> &header_fields) OV_REQUIRES(_decoder_lock);
			bool DecodeLiteralHeaderFieldWithoutIndexing(const std::shared_ptr<BitReader> &reader, std::vector<HeaderField> &header_fields) OV_REQUIRES(_decoder_lock);
			bool DecodeLiteralHeaderFieldNeverIndexed(const std::shared_ptr<BitReader> &reader, std::vector<HeaderField> &header_fields) OV_REQUIRES(_decoder_lock);

			bool DecodeDynamicTableSizeUpdate(const std::shared_ptr<BitReader> &reader) OV_REQUIRES(_decoder_lock);

			bool ReadLiteralHeaderField(uint8_t index_bits, const std::shared_ptr<BitReader> &reader, HeaderField &header_field) OV_REQUIRES(_decoder_lock);

			// Unsigned Little Endian Base 128
			bool ReadULEB128(const std::shared_ptr<BitReader> &reader, uint64_t &value) OV_REQUIRES(_decoder_lock);
			bool ReadString(const std::shared_ptr<BitReader> &reader, ov::String &value) OV_REQUIRES(_decoder_lock);

			const size_t _max_dynamic_table_size;
			TableConnector	_table_connector OV_GUARDED_BY(_decoder_lock);
			ov::Mutex _decoder_lock;
		};
	} // namespace hpack
} // namespace http