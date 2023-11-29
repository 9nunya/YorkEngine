rm -r build
mkdir build
cmake --no-warn-unused-cli -DCMAKE_EXPORT_COMPILE_COMMANDS=1 -SC:. -Bc:./build -G "Unix Makefiles"
rm compile_commands.json
mv build/compile_commands.json .