configure_lit_site_cfg(
  ${CMAKE_CURRENT_SOURCE_DIR}/lit.site.cfg.py.in
  ${CMAKE_CURRENT_BINARY_DIR}/lit.site.cfg.py

  MAIN_CONFIG
  ${CMAKE_CURRENT_SOURCE_DIR}/lit.cfg.py
)

set(
  CHECKMATE_TEST_DEPS

  CHECKmate
  FileCheck
  count
  not
  split-file
)

add_custom_target(CHECKmate-test-depends DEPENDS ${CHECKMATE_TEST_DEPS})

add_lit_testsuite(
  check-CHECKmate

  "Running the CHECKmate regression tests"
  ${CMAKE_CURRENT_BINARY_DIR}

  DEPENDS
  ${CHECKMATE_TEST_DEPS}
)

add_lit_testsuites(
  CHECKMATE

  ${CMAKE_CURRENT_SOURCE_DIR}

  DEPENDS
  ${CHECKMATE_TEST_DEPS}
)
