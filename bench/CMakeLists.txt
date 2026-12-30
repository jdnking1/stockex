add_executable(abReplay ab_replay.cpp)
target_link_libraries(abReplay PRIVATE libexchange)

add_executable(bestCaseMatch best_case_match.cpp)
target_link_libraries(bestCaseMatch PRIVATE libexchange)
