libfsearch_core_sources = [
    'fsearch_array.c',
    'fsearch_config.c',
    'fsearch_database.c',
    'fsearch_database_chunked_array.c',
    'fsearch_database_entry.c',
    'fsearch_database_entry_info.c',
    'fsearch_database_exclude.c',
    'fsearch_database_exclude_manager.c',
    'fsearch_database_file.c',
    'fsearch_database_include.c',
    'fsearch_database_include_manager.c',
    'fsearch_database_index.c',
    'fsearch_database_index_store.c',
    'fsearch_database_info.c',
    'fsearch_database_rescan_manager.c',
    'fsearch_database_scan.c',
    'fsearch_database_search_info.c',
    'fsearch_database_search_view.c',
    'fsearch_database_sort.c',
    'fsearch_database_work.c',
    'fsearch_file_utils.c',
    'fsearch_filter.c',
    'fsearch_filter_manager.c',
    'fsearch_folder_monitor_event.c',
    'fsearch_main_context_utils.c',
    'fsearch_query.c',
    'fsearch_query_match_data.c',
    'fsearch_query_matchers.c',
    'fsearch_query_node.c',
    'fsearch_query_lexer.c',
    'fsearch_query_parser.c',
    'fsearch_query_tree.c',
    'fsearch_selection.c',
    'fsearch_size_utils.c',
    'fsearch_string_utils.c',
    'fsearch_time_utils.c',
    'fsearch_utf.c',
]

if have_inotify
    libfsearch_core_sources += 'fsearch_folder_monitor_inotify.c'
endif

if have_fanotify
    libfsearch_core_sources += 'fsearch_folder_monitor_fanotify.c'
endif

fsearch_core_deps = [
    cc.find_library('m', required: true),
    dependency('gio-unix-2.0', version: '>= 2.72'),
    dependency('pango', version: '>= 1.0'),
    dependency('libpcre2-8', version: '>= 10.21'),
    dependency('icu-uc', version: '>= 4.4'),
]

fsearch_enums_headers = [
    'fsearch_result.h'
]

fsearch_enums = gnome.mkenums_simple('fsearch_enums',
                                     sources : fsearch_enums_headers,
)

libfsearch_include_dirs = include_directories('.')

libfsearch_core = static_library(
    'fsearch_core',
    libfsearch_core_sources + fsearch_enums,
    dependencies: fsearch_core_deps,
    include_directories: fsearch_include_dirs,
)

# Used by the test suite
libfsearch_core_dep = declare_dependency(
    link_with: libfsearch_core,
    include_directories: [
        fsearch_include_dirs,
        libfsearch_include_dirs
    ],
    dependencies: fsearch_core_deps,
)


fsearch_model_sources = files(
    'fsearch_clipboard_content.c',
    'fsearch_database_job.c',
    'fsearch_result_model.c',
)
fsearch_resources = gnome.compile_resources('fsearch_resources',
    'fsearch_application.gresource.xml',
    source_dir: ['.', '../data'],
    c_name: 'fsearch_application',
)
fsearch_sources = files('fsearch_application.c', 'fsearch_application_preferences.c') + fsearch_model_sources + fsearch_resources
fsearch_deps = [
    libfsearch_core_dep,
    dependency('gtk4', version: '>= 4.24'),
    dependency('libadwaita-1', version: '>= 1.10'),
]
fsearch = executable('fsearch', fsearch_sources,
    dependencies: fsearch_deps, install: true)
fsearch_frontend_test = executable('test_frontend',
    files('tests/test_frontend.c') + fsearch_model_sources,
    dependencies: fsearch_deps, install: false)
test('test_frontend', fsearch_frontend_test,
    env: ['G_DEBUG=fatal-criticals'], timeout: 180)

subdir('tests')
