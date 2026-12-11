set(SOURCES PosixDirectory.cpp
            PosixFile.cpp)

set(HEADERS PosixDirectory.h
            PosixFile.h)

if(TARGET ${APP_NAME_LC}::SmbClient)
  list(APPEND SOURCES SMBDirectory.cpp
                      SMBFile.cpp
                      SMBWSDiscovery.cpp
                      SMBWSDiscoveryListener.cpp
                      SMBWSDiscoveryUtils.cpp
                      SMBZeroconfServers.cpp)
  list(APPEND HEADERS SMBDirectory.h
                      SMBFile.h
                      SMBWSDiscovery.h
                      SMBWSDiscoveryListener.h
                      SMBWSDiscoveryUtils.h
                      SMBZeroconfServers.h)
endif()

core_add_library(platform_posix_filesystem)
