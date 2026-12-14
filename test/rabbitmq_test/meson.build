if get_option('buildtype') == 'debug'
    rabbit_test_lib = tm_transport_lib_debug
else
    rabbit_test_lib = tm_transport_lib
endif
executable('rabbitmq_test', 'RabbitMQTest.cpp', include_directories: inc,
    dependencies: common_deps, link_with: rabbit_test_lib, install: false)
executable('rabbitmq_bench', 'RabbitMQBench.cpp', include_directories: inc,
    dependencies: common_deps, link_with: rabbit_test_lib, install: false)
if build_machine.system() == 'linux'
    executable('rabbitmq_publish_failure_test', 'RabbitMQPublishFailureTest.cpp',
        include_directories: inc, dependencies: common_deps, link_with: rabbit_test_lib,
        link_args: ['-Wl,--wrap=amqp_basic_publish'], install: false)
endif
executable('rabbitmq_ttl_test', 'RabbitMQTTLTest.cpp', include_directories: inc,
    dependencies: common_deps, link_with: rabbit_test_lib, install: false)
if build_machine.system() == 'linux'
    executable('rabbitmq_review_test', 'RabbitMQReviewTest.cpp',
        include_directories: inc, dependencies: common_deps, link_with: rabbit_test_lib,
        link_args: ['-Wl,--wrap=amqp_new_connection', '-Wl,--wrap=amqp_destroy_connection',
                    '-Wl,--wrap=amqp_consume_message', '-Wl,--wrap=amqp_basic_ack',
                    '-Wl,--wrap=amqp_basic_reject', '-Wl,--wrap=amqp_basic_publish'], install: false)
endif

if build_machine.system() == 'linux'
    rabbit_sanitizer_compile = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-O1']
    rabbit_sanitizer_link = ['-fsanitize=address,undefined']
    rabbit_review_wrap = ['-Wl,--wrap=amqp_new_connection', '-Wl,--wrap=amqp_destroy_connection',
                          '-Wl,--wrap=amqp_consume_message', '-Wl,--wrap=amqp_basic_ack',
                          '-Wl,--wrap=amqp_basic_reject', '-Wl,--wrap=amqp_basic_publish']
    rabbit_sanitized_lib = static_library('rabbitmq_component_sanitized',
        ['../../src/rabbitmq/RabbitMQComponent.cpp', '../../src/ConnectionLocator.cpp'],
        include_directories: inc, dependencies: common_deps, cpp_args: rabbit_sanitizer_compile,
        build_by_default: false, install: false)
    executable('rabbitmq_review_sanitized', 'RabbitMQReviewTest.cpp',
        include_directories: inc, dependencies: common_deps, link_with: rabbit_sanitized_lib,
        cpp_args: rabbit_sanitizer_compile, link_args: rabbit_sanitizer_link + rabbit_review_wrap,
        build_by_default: false, install: false)
    executable('rabbitmq_test_sanitized', 'RabbitMQTest.cpp',
        include_directories: inc, dependencies: common_deps, link_with: rabbit_sanitized_lib,
        cpp_args: rabbit_sanitizer_compile, link_args: rabbit_sanitizer_link,
        build_by_default: false, install: false)
    executable('rabbitmq_bench_sanitized', 'RabbitMQBench.cpp',
        include_directories: inc, dependencies: common_deps, link_with: rabbit_sanitized_lib,
        cpp_args: rabbit_sanitizer_compile, link_args: rabbit_sanitizer_link,
        build_by_default: false, install: false)
endif
