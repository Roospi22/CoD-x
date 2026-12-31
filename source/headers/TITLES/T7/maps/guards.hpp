#pragma once

void t7_map_guards_install();
void t7_script_room_install();
void t7_script_strings_install();
bool t7_script_strings_free(uint32_t id, const uint8_t* entry, uint32_t length);
void t7_asset_room_install();
void t7_table_text_install();
void t7_asset_room(int32_t type, uintptr_t header);
