add_library(fcitx5-hazkey SHARED
    hazkey_state.cpp
    hazkey_engine.cpp
    hazkey_candidate.cpp
    hazkey_preedit.cpp
    hazkey_frontend_adapter.cpp
    live_convert_mode.cpp
)

# protobuf生成はhazkey-frontend-commonへ移して、両フロントエンドで1度だけ行う
# fcitx5-hazkey-communityは、そのライブラリをリンクする
# hazkey_constants.hには、アドオンのPROJECT_VERSIONを埋め込むため、ここで生成する
configure_file(hazkey_constants.h.in hazkey_constants.h @ONLY)

target_include_directories(fcitx5-hazkey PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(fcitx5-hazkey PRIVATE hazkey-frontend-common Fcitx5::Core Fcitx5::Config)

# Instance::showCustomInputMethodInformation()は、Fcitx 5.1.11以降で利用できる
# 古いバージョン (Ubuntu 24.04は5.1.7) でもビルドできるよう、Zenzai切替通知はAPIが利用可能な場合だけコンパイルする
if(Fcitx5Core_VERSION VERSION_GREATER_EQUAL "5.1.11")
    target_compile_definitions(fcitx5-hazkey PRIVATE
        HAZKEY_HAS_SHOW_CUSTOM_IM_INFO=1)
endif()

# CandidateWord::setComment() は、Fcitx 5.1.9以降で利用できる
# 5.1.8以前では、誤字の訂正候補の注記「*[訂正]*」を表示しない (候補自体は表示する)
# テストのfcitx5_hazkey_testにも同じ定義が必要なため、変数に保持する
if(Fcitx5Core_VERSION VERSION_GREATER_EQUAL "5.1.9")
    set(HAZKEY_CANDIDATE_COMMENT_DEFINITION HAZKEY_HAS_CANDIDATE_COMMENT=1)
    target_compile_definitions(fcitx5-hazkey PRIVATE
        ${HAZKEY_CANDIDATE_COMMENT_DEFINITION})
endif()

if(BUILD_TESTING)
    # 候補リスト・プレエディット・ライブ変換トグルの単体テスト
    # Releaseビルドでもassert()を有効にするためNDEBUGを解除する
    add_executable(fcitx5_hazkey_test
        fcitx5_hazkey_test.cpp
        hazkey_candidate.cpp
        hazkey_preedit.cpp
        live_convert_mode.cpp)
    target_link_libraries(fcitx5_hazkey_test PRIVATE
        Fcitx5::Core hazkey-frontend-common)
    target_compile_definitions(fcitx5_hazkey_test PRIVATE
        ${HAZKEY_CANDIDATE_COMMENT_DEFINITION})
    target_compile_options(fcitx5_hazkey_test PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-UNDEBUG>
        $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>)
    add_dependencies(fcitx5_hazkey_test hazkey-proto-headers)
    add_test(NAME fcitx5_hazkey_test COMMAND fcitx5_hazkey_test)

    # 共通トランスポートのテストはhazkey-frontend-common/CMakeLists.txtで登録する
    # fcitx5-hazkey-communityを無効にしてこのディレクトリを追加しないIBus単独ビルドでも実行する
endif()

# fcitx5-hazkey-community.soとしてインストールして、アドオン名をhazkey-communityとする
# 上流版のfcitx5-hazkeyパッケージと共存できるようにする
set_target_properties(fcitx5-hazkey PROPERTIES PREFIX "" OUTPUT_NAME fcitx5-hazkey-community)
install(TARGETS fcitx5-hazkey DESTINATION "${FCITX_INSTALL_LIBDIR}/fcitx5")

configure_file(hazkey-addon.conf.in.in hazkey-addon.conf.in @ONLY)
fcitx5_translate_desktop_file("${CMAKE_CURRENT_BINARY_DIR}/hazkey-addon.conf.in" "hazkey-addon.conf")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/hazkey-addon.conf" RENAME hazkey-community.conf DESTINATION "${FCITX_INSTALL_PKGDATADIR}/addon")

fcitx5_translate_desktop_file(hazkey-im.conf.in hazkey-im.conf)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/hazkey-im.conf" RENAME hazkey-community.conf DESTINATION "${FCITX_INSTALL_PKGDATADIR}/inputmethod")
