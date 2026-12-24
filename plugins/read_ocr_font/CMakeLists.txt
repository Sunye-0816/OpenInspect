# 传统算法文字识别 read.ocr_font、read.ocr_font_fixtured（任务 037）：把字一个个分出来，和教过的字模比。
oi_add_plugin(read_ocr_font
  SOURCES
    glyph.cpp
    ocr_font.cpp
    line_finder.cpp
    line_reader.cpp
    read_ocr_font_op.cpp
  LIBS
    oi::text_region
    oi::ocr_font_file)
