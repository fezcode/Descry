# Turn a binary file into a C source holding its bytes, so the app ships
# it inside the executable (no extra file for every package to carry).
#   cmake -DIN=<file> -DOUT=<file.c> -DSYM=<name> -P embed_file.cmake
# Defines `const unsigned char SYM[]` and `const unsigned long SYM_len`.
file(READ "${IN}" hex HEX)
string(LENGTH "${hex}" hexlen)
math(EXPR n "${hexlen} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," body "${hex}")
# Break the one huge line every 32 bytes (5 chars per byte) to keep
# compilers and editors comfortable.
string(REGEX REPLACE "((0x[0-9a-f][0-9a-f],){32})" "\\1\n" body "${body}")
file(WRITE "${OUT}"
  "/* Generated from ${IN} by cmake/embed_file.cmake. Do not edit. */\n"
  "const unsigned char ${SYM}[] = {\n${body}\n};\n"
  "const unsigned long ${SYM}_len = ${n}UL;\n")
