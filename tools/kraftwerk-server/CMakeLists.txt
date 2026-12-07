add_llvm_executable(kraftwerk-server kraftwerk-server.cpp)
llvm_update_compile_flags(kraftwerk-server)
# cpp-httplib needs exceptions and threads.
if(MSVC)
  target_compile_options(kraftwerk-server PRIVATE /EHsc)
else()
  target_compile_options(kraftwerk-server PRIVATE -fexceptions)
endif()
target_include_directories(kraftwerk-server PRIVATE
  ${KRAFTWERK_SOURCE_DIR}/third_party/httplib)
target_compile_definitions(kraftwerk-server PRIVATE
  KRAFTWERK_WEB_DIST="${KRAFTWERK_SOURCE_DIR}/web/dist")
find_package(Threads REQUIRED)
target_link_libraries(kraftwerk-server PRIVATE
  KraftwerkService
  Threads::Threads
  )
# Enable native HTTPS in cpp-httplib when OpenSSL is available (otherwise
# kraftwerk-server falls back to curl for https:// LLM endpoints).
if(APPLE AND NOT DEFINED OPENSSL_ROOT_DIR)
  foreach(_ossl_hint /opt/homebrew/opt/openssl@3 /usr/local/opt/openssl@3)
    if(EXISTS "${_ossl_hint}")
      set(OPENSSL_ROOT_DIR "${_ossl_hint}")
      break()
    endif()
  endforeach()
endif()
find_package(OpenSSL QUIET)
if(OpenSSL_FOUND)
  target_compile_definitions(kraftwerk-server PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT)
  target_link_libraries(kraftwerk-server PRIVATE OpenSSL::SSL OpenSSL::Crypto)
  if(APPLE)
    target_compile_definitions(kraftwerk-server PRIVATE CPPHTTPLIB_USE_CERTS_FROM_MACOSX_KEYCHAIN)
    target_link_libraries(kraftwerk-server PRIVATE "-framework CoreFoundation" "-framework Security")
  endif()
endif()
