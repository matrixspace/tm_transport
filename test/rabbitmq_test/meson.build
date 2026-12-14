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
