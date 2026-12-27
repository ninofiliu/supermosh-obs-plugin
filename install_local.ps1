Remove-Item -Recurse -Force "$env:ALLUSERSPROFILE\obs-studio\plugins\supermosh"
cmake --build build_x64 --config RelWithDebInfo
cmake --install build_x64 --config RelWithDebInfo
