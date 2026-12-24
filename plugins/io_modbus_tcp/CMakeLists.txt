# Modbus TCP 输出插件（io.modbus_tcp）：只依赖核心，不需要 OpenCV。
oi_add_plugin(io_modbus_tcp SOURCES modbus_tcp_op.cpp LIBS oi::modbus_tcp)
