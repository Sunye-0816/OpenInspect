# 深度学习文字识别 read.ocr、read.ocr_fixtured（任务 037）：PP-OCRv6 找文字行、读内容，运行时从注册表取推理后端。
# 模型不在这里编，见 cmake/OiOcrModels.cmake。
oi_add_plugin(read_ocr
  SOURCES
    ocr_model.cpp
    text_detector.cpp
    text_recognizer.cpp
    read_ocr_op.cpp
  LIBS
    oi::text_region)
