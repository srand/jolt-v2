project('colors', 'cpp', default_options : ['cpp_std=c++17'])

colors = library('colors', 'src/colors.cpp',
  include_directories : include_directories('include'),
  install : true)

install_headers('include/colors/colors.h', subdir : 'colors')
