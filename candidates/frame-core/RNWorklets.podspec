require "json"

package = JSON.parse(File.read(File.join(__dir__, "package.json")))

# Pod name, header path and C++ surface are what react-native-reanimated
# expects (docs/INTERFACE.md section 4).
Pod::Spec.new do |s|
  s.name                 = "RNWorklets"
  s.version              = package["version"]
  s.summary              = package["description"]
  s.license              = package["license"]
  s.authors              = "worklets-rewrite-bench"
  s.homepage             = "https://github.com/tian000/worklets-rewrite"
  s.platforms            = { :ios => "15.1" }
  s.source               = { :git => "https://github.com/tian000/worklets-rewrite.git" }
  s.source_files         = "Common/cpp/**/*.{h,cpp}", "apple/**/*.{h,m,mm}"
  s.public_header_files  = "Common/cpp/worklets/Compat/StableApi.h"
  s.header_mappings_dir  = "Common/cpp"
  s.pod_target_xcconfig  = {
    "CLANG_CXX_LANGUAGE_STANDARD" => "c++20",
    "HEADER_SEARCH_PATHS" => '"$(PODS_TARGET_SRCROOT)/Common/cpp"',
    "OTHER_CPLUSPLUSFLAGS" => "$(inherited) -Wall -Wextra -Werror -Wthread-safety -Wswitch-enum -Wshadow -Wimplicit-fallthrough",
  }
  install_modules_dependencies(s)
end
