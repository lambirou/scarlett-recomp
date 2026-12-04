#pragma once

namespace x2w {

inline constexpr unsigned raw_heap_page_shift = 8;
inline constexpr unsigned raw_heap_slot_count = 2u << 20;
inline constexpr unsigned raw_heap_directory_words = raw_heap_slot_count >> raw_heap_page_shift;
inline constexpr unsigned mesh_heap_block_shift = 5;
inline constexpr unsigned mesh_heap_blocks_per_page = 1u << (raw_heap_page_shift - mesh_heap_block_shift);
inline constexpr unsigned mesh_heap_block_words = 2;
inline constexpr unsigned mesh_heap_record_words = 4;
inline constexpr unsigned mesh_heap_null_record = raw_heap_directory_words + mesh_heap_blocks_per_page * mesh_heap_block_words;
inline constexpr unsigned raw_heap_physical_index_bits = 20;
inline constexpr unsigned raw_heap_physical_index_mask = (1u << raw_heap_physical_index_bits) - 1;

}  // namespace x2w
