# 原因調査用のログ (src/mona2_debug_log.c)。CONFIG_MONA2_DEBUG_LOG=y のビルドでだけ入る。
target_sources_ifdef(CONFIG_MONA2_DEBUG_LOG app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/src/mona2_debug_log.c)
