// Standalone Asio, separate compilation unit (ASIO_SEPARATE_COMPILATION is a PUBLIC define of gt_asio):
// every Asio consumer only sees declarations; the out-of-line implementation is compiled exactly once here.
#include <asio/impl/src.hpp>
