require "json"

package = JSON.parse(File.read(File.join(__dir__, "package.json")))

Pod::Spec.new do |s|
  s.name         = "RuntimeTestObserver"
  s.version      = package["version"]
  s.summary      = package["description"]
  s.license      = package["license"]
  s.authors      = "worklets-rewrite-bench"
  s.homepage     = "https://github.com/software-mansion/react-native-reanimated"
  s.platforms    = { :ios => "15.1" }
  s.source       = { :git => "https://example.invalid/runtime-test-observer.git" }
  s.source_files = "ios/**/*.{h,m,mm}"
  s.dependency "RNScreens"
  install_modules_dependencies(s)
end
