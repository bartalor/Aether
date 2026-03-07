# libaether — client library (publisher + subscriber API)

add_library(aether SHARED
    local/shm.cpp
    local/publish.cpp
    local/consume.cpp
    local/subscribe.cpp
    remote/remote_publisher.cpp
    remote/remote_subscriber.cpp
)

# -lrt is required on Linux for shm_open() and shm_unlink().
# These live in the POSIX realtime extensions library, not libc.
target_link_libraries(aether PRIVATE rt)
