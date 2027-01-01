add_test(NAME example-connectivity-check
         COMMAND ${Python_EXECUTABLE}
                 ${CMAKE_CURRENT_LIST_DIR}/connectivity_check.py)

set_tests_properties(example-connectivity-check
                     PROPERTIES ENVIRONMENT "PYTHONPATH=${PY_BINDINGS_PATH}")

add_test(NAME example-unconnected-inputs
         COMMAND ${Python_EXECUTABLE}
                 ${CMAKE_CURRENT_LIST_DIR}/unconnected_inputs.py)

set_tests_properties(example-unconnected-inputs
                     PROPERTIES ENVIRONMENT "PYTHONPATH=${PY_BINDINGS_PATH}")

add_test(NAME example-driver-lookup
         COMMAND ${Python_EXECUTABLE}
                 ${CMAKE_CURRENT_LIST_DIR}/driver_lookup.py)

set_tests_properties(example-driver-lookup
                     PROPERTIES ENVIRONMENT "PYTHONPATH=${PY_BINDINGS_PATH}")

add_test(NAME example-clock-domain-map
         COMMAND ${Python_EXECUTABLE}
                 ${CMAKE_CURRENT_LIST_DIR}/clock_domain_map.py)

set_tests_properties(example-clock-domain-map
                     PROPERTIES ENVIRONMENT "PYTHONPATH=${PY_BINDINGS_PATH}")
