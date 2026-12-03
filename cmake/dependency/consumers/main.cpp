#ifndef OGI_DEPENDENCY_PROBE
#error "OGI_DEPENDENCY_PROBE must name the selected dependency probe"
#endif

extern "C" int OGI_DEPENDENCY_PROBE() noexcept;

int main() { return OGI_DEPENDENCY_PROBE(); }
