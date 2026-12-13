# Lore companions: lore characters (Jaina Proudmoore, Sally Whitemane, ...) as party companions, built on the bot module's own
# companions (src/modules/PlayerbotV2). Only built with the bot module (-DBUILD_PLAYERBOT_V2=1). The lines and the companion
# table are world database rows (forever-realm: tools/lore_companions.py, custom-sql/095).

if(NOT BUILD_PLAYERBOT_V2)
  return()
endif()

add_library(lore-companions STATIC
  ${CMAKE_CURRENT_SOURCE_DIR}/LoreCompanions.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/LoreCompanionsConversation.h)

target_include_directories(lore-companions
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src/modules/PlayerbotV2
    ${CMAKE_SOURCE_DIR}/src/modules/PlayerbotV2/Api)

target_link_libraries(lore-companions
  PUBLIC
    trinity-core-interface
    game-interface
  PRIVATE
    shared
    common)

target_compile_definitions(lore-companions PRIVATE TRINITY_PLAYERBOT_V2=1)

set_target_properties(lore-companions
  PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    FOLDER "src/modules/LoreCompanions")

# The bot module's libraries come in through `modules` (it links every module library), so its symbols resolve at the final link.
trinity_add_module(lore-companions AddSC_lore_companions)
