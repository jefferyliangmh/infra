#include <infra/core/error.hpp>
int main() { return infra::Errc::internal_error == infra::Errc::internal_error ? 0 : 1; }
