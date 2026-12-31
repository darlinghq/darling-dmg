cmake_minimum_required(VERSION 3.13)

project(darling-dmg CXX)

set(apfs_source_default "")
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/apfs-fuse/ApfsLib/ApfsContainer.cpp")
	set(apfs_source_default "${CMAKE_CURRENT_SOURCE_DIR}/third_party/apfs-fuse")
endif ()
set(APFS_FUSE_SOURCE_DIR "${apfs_source_default}" CACHE PATH "apfs-fuse source tree for read-only APFS, or empty to disable")
if (APFS_FUSE_SOURCE_DIR AND NOT EXISTS "${APFS_FUSE_SOURCE_DIR}/ApfsLib/ApfsContainer.cpp")
	message(FATAL_ERROR "APFS_FUSE_SOURCE_DIR must point to an initialized apfs-fuse source tree")
endif ()

set(dmg_sources
	src/unichar.cpp
	src/MacRoman.cpp
	src/Reader.cpp
	src/FileReader.cpp
	src/HFSVolume.cpp
	src/AppleDisk.cpp
	src/SubReader.cpp
	src/HFSBTree.cpp
	src/HFSFork.cpp
	src/HFSCatalogBTree.cpp
	src/HFSExtentsOverflowBTree.cpp
	src/HFSAttributeBTree.cpp

	src/DMGDisk.cpp
	src/DMGPartition.cpp
	src/DMGDecompressor.cpp
	src/adc.cpp
	src/HFSZlibReader.cpp
	src/HFSDecmpfsReader.cpp
	src/MemoryReader.cpp

	src/GPTDisk.cpp
	
	src/MacBinary.cpp
	src/ResourceFork.cpp
	src/ImageResourceFork.cpp
	src/NDIFReader.cpp
	src/CacheZone.cpp
	src/CachedReader.cpp

	src/HFSHighLevelVolume.cpp
	src/HFSReadOnlyVolume.cpp
	src/ClassicHFSBTree.cpp
	src/ClassicHFSStorage.cpp
	src/ClassicHFSVolume.cpp
	src/MFSStorage.cpp
	src/MFSVolume.cpp
	src/ProDOSStorage.cpp
	src/ProDOSVolume.cpp
	src/TwoIMGReader.cpp
	src/MOOFReader.cpp
	src/FloppyTrack.cpp
	src/FloppyAttributes.cpp
	src/ISO9660Volume.cpp
	src/DiskImage.cpp
	src/WritableStore.cpp
	src/WritePartitionMap.cpp
	src/UDIFWriter.cpp
	src/ImageCommands.cpp
	src/HFSWriteTree.cpp
	src/HFSWriteVolume.cpp
	src/DARTImage.cpp
	src/LicenseAgreement.cpp
	src/MountPointName.cpp
)


# This part of CMakeLists.txt is for when building darling-dmg
# as a standalone FUSE module outside of Darling.
if (NOT DARLING)

set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH}
	"${CMAKE_CURRENT_SOURCE_DIR}/cmake_modules/")

add_definitions(-D_FILE_OFFSET_BITS=64)

include(FindLibXml2)

find_package(LibXml2 REQUIRED)
find_package(Threads REQUIRED)
include_directories(${LIBXML2_INCLUDE_DIR})

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
	add_library(dmg-fuse-write STATIC src/FuseWriteSession.cpp src/FuseWriteMount.cpp)
	target_link_libraries(dmg-fuse-write dmg Threads::Threads -licuuc -lfuse)
	set(dmg_host_fuse dmg-fuse-write)
endif ()

if (WITH_TESTS)
	enable_testing()
	find_package(Boost COMPONENTS unit_test_framework REQUIRED)

	add_definitions(-DBOOST_TEST_DYN_LINK ) # -DDEBUG

	set(CacheTest_SRC
		test/CacheTest.cpp
		src/CacheZone.cpp
		src/CachedReader.cpp
		src/Reader.cpp
		src/MemoryReader.cpp
	)

	add_executable(CacheTest ${CacheTest_SRC})
	target_link_libraries(CacheTest ${Boost_UNIT_TEST_FRAMEWORK_LIBRARY})
	add_test(NAME CacheTest COMMAND CacheTest)
endif (WITH_TESTS)

# Tests that need no Boost: cmake -DWITH_DMG_TESTS=ON, then ctest
if (WITH_DMG_TESTS)
	enable_testing()
	find_program(DMG_FSCK_HFSPLUS NAMES fsck.hfsplus DOC "Optional HFS+ checker for writer tests")
	option(DMG_LONG_WRITE_TESTS "Run extended HFS+ writer tests and benchmarks" OFF)
	set(dmg_fsck "")
	if (DMG_FSCK_HFSPLUS)
		set(dmg_fsck "${DMG_FSCK_HFSPLUS}")
	endif ()
	add_executable(HFSWriteCheck test/HFSWriteCheck.cpp)
	target_compile_definitions(HFSWriteCheck PRIVATE HFS_WRITE_CHECK_MAIN)
	target_include_directories(HFSWriteCheck PRIVATE src)
	target_link_libraries(HFSWriteCheck dmg -licuuc)
	add_executable(HFSWriteTest test/test-hfs-write.cpp test/HFSWriteCheck.cpp)
	target_include_directories(HFSWriteTest PRIVATE src)
	target_link_libraries(HFSWriteTest dmg Threads::Threads -licuuc -lz)
	set(dmg_write_suites containers sparse-indexes operations names links random scale fill interruption reproducer)
	if (DMG_LONG_WRITE_TESTS)
		list(APPEND dmg_write_suites fill-long large-geometry performance throughput throughput-sync
			letters fragmented-attributes reproducer-matrix)
	endif ()
	foreach(suite IN LISTS dmg_write_suites)
		set(long_arg "")
		if (DMG_LONG_WRITE_TESTS AND suite STREQUAL "random")
			set(long_arg long)
		endif ()
		add_test(NAME HFSWrite-${suite} COMMAND HFSWriteTest "${suite}" "${dmg_fsck}" ${long_arg})
		set_tests_properties(HFSWrite-${suite} PROPERTIES TIMEOUT 60)
	endforeach ()
	if (DMG_LONG_WRITE_TESTS)
		set_tests_properties(HFSWrite-fill-long HFSWrite-random HFSWrite-throughput HFSWrite-throughput-sync
			PROPERTIES TIMEOUT 900)
		set_tests_properties(HFSWrite-reproducer-matrix HFSWrite-letters HFSWrite-fragmented-attributes
			PROPERTIES TIMEOUT 180)
	endif ()

	add_executable(DMGPartitionNamesTest test/test-dmg-partition-names.cpp)
	target_include_directories(DMGPartitionNamesTest PRIVATE src)
	target_link_libraries(DMGPartitionNamesTest dmg)
	add_test(NAME DMGPartitionNamesTest COMMAND DMGPartitionNamesTest)

	add_executable(GPTSectorSizesTest test/test-gpt-sector-sizes.cpp)
	target_include_directories(GPTSectorSizesTest PRIVATE src)
	target_link_libraries(GPTSectorSizesTest dmg)
	add_test(NAME GPTSectorSizesTest COMMAND GPTSectorSizesTest
		"${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/classic-hfs.img.gz")

	add_executable(DMGResourceForkTest test/test-dmg-resource-fork.cpp)
	target_include_directories(DMGResourceForkTest PRIVATE src)
	target_link_libraries(DMGResourceForkTest dmg)
	add_test(NAME DMGResourceForkTest COMMAND DMGResourceForkTest)

	add_executable(DMGRunTableTest test/test-dmg-run-table.cpp)
	target_include_directories(DMGRunTableTest PRIVATE src)
	target_link_libraries(DMGRunTableTest dmg)
	add_test(NAME DMGRunTableTest COMMAND DMGRunTableTest)

	add_executable(DMGLZMATest test/test-dmg-lzma.cpp)
	target_include_directories(DMGLZMATest PRIVATE src)
	target_link_libraries(DMGLZMATest dmg -llzma)
	add_test(NAME DMGLZMATest COMMAND DMGLZMATest "${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/hfs-lzma.dmg")

	add_executable(ReadPathTest test/test-read-path.cpp)
	target_include_directories(ReadPathTest PRIVATE src)
	target_link_libraries(ReadPathTest dmg)
	add_test(NAME ReadPathTest COMMAND ReadPathTest)

	add_executable(HFSBTreeAlignmentTest test/test-hfs-btree-alignment.cpp)
	target_include_directories(HFSBTreeAlignmentTest PRIVATE src)
	target_link_libraries(HFSBTreeAlignmentTest dmg)
	add_test(NAME HFSBTreeAlignmentTest COMMAND HFSBTreeAlignmentTest)

	add_executable(HFSBTreeBoundsTest test/test-hfs-btree-bounds.cpp)
	target_include_directories(HFSBTreeBoundsTest PRIVATE src)
	target_link_libraries(HFSBTreeBoundsTest dmg)
	add_test(NAME HFSBTreeBoundsTest COMMAND HFSBTreeBoundsTest)

	add_executable(ClassicHFSBTreeTest test/test-classic-hfs-btree.cpp)
	target_include_directories(ClassicHFSBTreeTest PRIVATE src)
	target_link_libraries(ClassicHFSBTreeTest dmg)
	add_test(NAME ClassicHFSBTreeTest COMMAND ClassicHFSBTreeTest)

	add_executable(ClassicHFSStorageTest test/test-classic-hfs-storage.cpp)
	target_include_directories(ClassicHFSStorageTest PRIVATE src)
	target_link_libraries(ClassicHFSStorageTest dmg)
	add_test(NAME ClassicHFSStorageTest COMMAND ClassicHFSStorageTest)

	add_executable(ISO9660Test test/test-iso9660.cpp)
	target_include_directories(ISO9660Test PRIVATE src)
	target_link_libraries(ISO9660Test dmg)
	add_test(NAME ISO9660Test COMMAND ISO9660Test "${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/classic-hfs.img.gz")
	set_tests_properties(ISO9660Test PROPERTIES TIMEOUT 60)

	add_executable(DiskCopy42Test test/test-diskcopy42.cpp)
	target_include_directories(DiskCopy42Test PRIVATE src)
	target_link_libraries(DiskCopy42Test dmg)
	add_test(NAME DiskCopy42Test COMMAND DiskCopy42Test
		"${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/classic-hfs.img.gz")

	add_executable(TwoIMGTest test/test-2img.cpp)
	target_include_directories(TwoIMGTest PRIVATE src)
	target_link_libraries(TwoIMGTest dmg)
	add_test(NAME TwoIMGTest COMMAND TwoIMGTest
		"${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/classic-hfs.img.gz")

	add_executable(MOOFTest test/test-moof.cpp)
	target_include_directories(MOOFTest PRIVATE src)
	target_link_libraries(MOOFTest dmg Threads::Threads -lz)
	add_test(NAME MOOFTest COMMAND MOOFTest
		"${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/classic-hfs.img.gz")

	add_executable(ProDOSReadPathTest test/test-prodos-read-path.cpp)
	target_include_directories(ProDOSReadPathTest PRIVATE src)
	target_link_libraries(ProDOSReadPathTest dmg)
	add_test(NAME ProDOSReadPathTest COMMAND ProDOSReadPathTest)

	add_executable(NDIFTest test/test-ndif.cpp)
	target_include_directories(NDIFTest PRIVATE src)
	target_link_libraries(NDIFTest dmg)
	add_test(NAME NDIFTest COMMAND NDIFTest)

	add_executable(DARTTest test/test-dart.cpp)
	target_include_directories(DARTTest PRIVATE src)
	target_link_libraries(DARTTest dmg)
	add_test(NAME DARTTest COMMAND DARTTest
		"${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/classic-hfs.img.gz")
	set_tests_properties(DARTTest PROPERTIES TIMEOUT 300)

	add_executable(ClassicHFSReadPathTest test/test-classic-hfs-read-path.cpp)
	target_include_directories(ClassicHFSReadPathTest PRIVATE src)
	target_link_libraries(ClassicHFSReadPathTest dmg)
	add_test(NAME ClassicHFSReadPathTest COMMAND ClassicHFSReadPathTest
		"${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/classic-hfs.img.gz"
		"${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/classic-hfs-fragmented.img.gz")

	add_executable(MFSReadPathTest test/test-mfs-read-path.cpp)
	target_include_directories(MFSReadPathTest PRIVATE src)
	target_link_libraries(MFSReadPathTest dmg)
	add_test(NAME MFSReadPathTest COMMAND MFSReadPathTest)

	add_test(NAME MissingImageTest COMMAND darling-dmg no-such-image.dmg mount-point)
	set_tests_properties(MissingImageTest PROPERTIES
		PASS_REGULAR_EXPRESSION "no-such-image.dmg: No such file or directory"
		FAIL_REGULAR_EXPRESSION "Possible reasons")
	add_test(NAME UnsupportedImageTest COMMAND darling-dmg "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" mount-point)
	set_tests_properties(UnsupportedImageTest PROPERTIES PASS_REGULAR_EXPRESSION "Possible reasons")

	add_executable(FuseErrorsTest test/test-fuse-errors.cpp)
	target_include_directories(FuseErrorsTest PRIVATE src)
	target_link_libraries(FuseErrorsTest -lfuse dmg ${dmg_host_fuse})
	add_test(NAME FuseErrorsTest COMMAND FuseErrorsTest)

	add_executable(FuseBSDFlagsTest test/test-fuse-bsd-flags.cpp)
	target_include_directories(FuseBSDFlagsTest PRIVATE src)
	target_link_libraries(FuseBSDFlagsTest -lfuse dmg ${dmg_host_fuse})
	add_test(NAME FuseBSDFlagsTest COMMAND FuseBSDFlagsTest)

	if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
		add_executable(ImageCommandsTest test/test-image-commands.cpp test/HFSWriteCheck.cpp)
		target_include_directories(ImageCommandsTest PRIVATE src)
		target_link_libraries(ImageCommandsTest dmg Threads::Threads -lz)
		foreach(suite options images failures other)
			add_test(NAME ImageCommands-${suite} COMMAND ImageCommandsTest "${suite}" "${dmg_fsck}"
				"${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
			set_tests_properties(ImageCommands-${suite} PROPERTIES TIMEOUT 60)
		endforeach ()
		if (DMG_LONG_WRITE_TESTS)
			add_test(NAME ImageCommands-matrix COMMAND ImageCommandsTest matrix "${dmg_fsck}"
				"${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
			set_tests_properties(ImageCommands-matrix PROPERTIES TIMEOUT 180)
		endif ()
		add_executable(FuseWriteImage test/make-fuse-write-image.cpp)
		target_include_directories(FuseWriteImage PRIVATE src)
		target_link_libraries(FuseWriteImage dmg)
		add_executable(FuseWriteTest test/test-fuse-write.cpp test/HFSWriteCheck.cpp)
		target_include_directories(FuseWriteTest PRIVATE src)
		target_link_libraries(FuseWriteTest dmg-fuse-write)
		foreach(suite operations admission durability termination model)
			add_test(NAME FuseWrite-${suite} COMMAND FuseWriteTest "${suite}" "${dmg_fsck}")
			set_tests_properties(FuseWrite-${suite} PROPERTIES TIMEOUT 60)
		endforeach ()
		# Give the large image workloads a head start in a parallel run.
		set_tests_properties(HFSWrite-fill HFSWrite-containers HFSWrite-interruption PROPERTIES COST 40)
		set_tests_properties(HFSWrite-scale HFSWrite-sparse-indexes HFSWrite-operations PROPERTIES COST 20)
		set_tests_properties(FuseWrite-durability PROPERTIES COST 15)
	endif ()

	add_executable(FuseNodesTest test/test-fuse-nodes.cpp)
	target_include_directories(FuseNodesTest PRIVATE src)
	add_test(NAME FuseNodesTest COMMAND FuseNodesTest)

	# With a real mount, where the host allows one
	if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND APFS_FUSE_SOURCE_DIR)
		add_executable(FuseListingTest test/test-fuse-listing.cpp)
		add_test(NAME FuseMountTest COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/test/test-fuse-mount.sh" $<TARGET_FILE:darling-dmg>
			"${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/apfs-lzfse.dmg" $<TARGET_FILE:FuseListingTest>)
		add_executable(FuseOldKernel test/test-fuse-old-kernel.cpp)
		target_include_directories(FuseOldKernel PRIVATE src)
		target_link_libraries(FuseOldKernel -lfuse dmg ${dmg_host_fuse})
		add_executable(FuseFailuresTest test/test-fuse-failures.cpp)
		add_test(NAME FuseOldKernelTest COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/test/test-fuse-mount.sh" $<TARGET_FILE:FuseOldKernel>
			"${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/apfs-lzfse.dmg" $<TARGET_FILE:FuseListingTest> $<TARGET_FILE:FuseFailuresTest>)
		set_tests_properties(FuseMountTest FuseOldKernelTest PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
	endif ()

	# stat_xlate.h has the layouts of these hosts
	if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|aarch64)$"
			AND CMAKE_SIZEOF_VOID_P EQUAL 8)
		add_executable(StatXlateTest test/test-stat-xlate.cpp)
		add_test(NAME StatXlateTest COMMAND StatXlateTest)
	endif ()

	add_executable(CachedReaderTest test/test-cached-reader.cpp)
	target_include_directories(CachedReaderTest PRIVATE src)
	target_link_libraries(CachedReaderTest dmg)
	add_test(NAME CachedReaderTest COMMAND CachedReaderTest)

	add_executable(DMGCacheSizeTest test/test-dmg-cache-size.cpp)
	target_include_directories(DMGCacheSizeTest PRIVATE src)
	target_link_libraries(DMGCacheSizeTest dmg)
	add_test(NAME DMGCacheSizeTest COMMAND DMGCacheSizeTest)

	add_executable(CacheExpiryTest test/test-cache-expiry.cpp)
	target_include_directories(CacheExpiryTest PRIVATE src)
	target_link_libraries(CacheExpiryTest dmg)
	add_test(NAME CacheExpiryTest COMMAND CacheExpiryTest)
	set_tests_properties(CacheExpiryTest PROPERTIES TIMEOUT 60)

	add_executable(HFSDecmpfsTest test/test-hfs-decmpfs.cpp)
	target_include_directories(HFSDecmpfsTest PRIVATE src)
	target_link_libraries(HFSDecmpfsTest dmg)
	add_test(NAME HFSDecmpfsTest COMMAND HFSDecmpfsTest)

	add_executable(HFSAttributeNameTest test/test-hfs-attribute-name.cpp)
	target_include_directories(HFSAttributeNameTest PRIVATE src)
	target_link_libraries(HFSAttributeNameTest dmg)
	add_test(NAME HFSAttributeNameTest COMMAND HFSAttributeNameTest)

	if (APFS_FUSE_SOURCE_DIR)
		target_compile_definitions(HFSDecmpfsTest PRIVATE COMPILE_WITH_LZFSE=1 DARLING_DMG_APFS)
		target_include_directories(HFSDecmpfsTest PRIVATE "${APFS_FUSE_SOURCE_DIR}/3rdparty/lzfse/src")
		target_link_libraries(HFSDecmpfsTest lzfse)
		target_compile_definitions(ReadPathTest PRIVATE COMPILE_WITH_LZFSE=1)
		target_include_directories(ReadPathTest PRIVATE "${APFS_FUSE_SOURCE_DIR}/3rdparty/lzfse/src")
		target_link_libraries(ReadPathTest lzfse)

		add_executable(APFSReadPathTest test/test-apfs-read-path.cpp)
		target_include_directories(APFSReadPathTest PRIVATE src)
		target_link_libraries(APFSReadPathTest dmg)
		add_test(NAME APFSReadPathTest COMMAND APFSReadPathTest "${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/apfs-lzfse.dmg")
	endif ()
endif (WITH_DMG_TESTS)

add_library(dmg SHARED ${dmg_sources})
target_compile_features(dmg PRIVATE cxx_std_11)
target_link_libraries(dmg Threads::Threads -licuuc -lcrypto -lz -lbz2 -llzma ${LIBXML2_LIBRARY})
if (APFS_FUSE_SOURCE_DIR)
	# apfs-fuse declares CMake 3.0, whose policy version CMake 4 rejects.
	if (CMAKE_VERSION VERSION_GREATER_EQUAL "4.0" AND
			(NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM OR CMAKE_POLICY_VERSION_MINIMUM VERSION_LESS "3.5"))
		set(CMAKE_POLICY_VERSION_MINIMUM "3.5")
	endif ()
	add_subdirectory("${APFS_FUSE_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/apfs-fuse" EXCLUDE_FROM_ALL)
	set_target_properties(apfs crypto lzfse PROPERTIES POSITION_INDEPENDENT_CODE ON)
	target_sources(dmg PRIVATE src/APFSReadOnlyVolume.cpp)
	target_include_directories(dmg PRIVATE "${APFS_FUSE_SOURCE_DIR}" "${APFS_FUSE_SOURCE_DIR}/3rdparty/lzfse/src")
	target_compile_definitions(dmg PRIVATE DARLING_DMG_APFS COMPILE_WITH_LZFSE=1)
	target_link_libraries(dmg apfs)
endif ()
install(TARGETS dmg DESTINATION lib)

add_executable(darling-dmg
	src/main-fuse.cpp
)

SET(CMAKE_INSTALL_RPATH "${CMAKE_INSTALL_PREFIX}/lib")
SET(CMAKE_BUILD_WITH_INSTALL_RPATH TRUE) 
SET(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)

target_link_libraries(darling-dmg -lfuse dmg ${dmg_host_fuse})
install(TARGETS darling-dmg RUNTIME DESTINATION bin)

# This is used in Darling build.
else (NOT DARLING)
	include(wrap_elf)
	include(darling_exe)
	include(darling_static_lib)
	include(FindPkgConfig)

	add_definitions(-D_FILE_OFFSET_BITS=64 -DCOMPILE_WITH_LZFSE=1)

	pkg_check_modules(FUSE REQUIRED fuse)

	include_directories(
		${FUSE_INCLUDE_DIRS}
	)

	SET(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++17 -nostdinc")

	wrap_elf(fuse libfuse.so)

	include_directories(${CMAKE_CURRENT_SOURCE_DIR}/include)

	# Darling's private disk-image library, used by hdiutil and DiskImageMounter.
	set(DYLIB_INSTALL_NAME "/usr/lib/darling/libdarling-dmg.dylib")
	add_darling_library(darling-dmg
		${dmg_sources}
		src/darling_dmg.cpp
	)
	# links the LibreSSL 2.8.3 libcrypto.44, so compile against its headers
	target_include_directories(darling-dmg BEFORE PRIVATE ${CMAKE_SOURCE_DIR}/src/external/libressl-2.8.3/include)
	target_link_libraries(darling-dmg PRIVATE system cxx icucore z bz2 crypto44 xml2 iconv lzfse lzma compression)
	if (APFS_FUSE_SOURCE_DIR)
		# Build the reader directly for the guest. The existing Darling mount
		# process consumes it in the same address space as the image reader.
		set(apfs_cpp_sources
			ApfsLib/ApfsContainer.cpp
			ApfsLib/ApfsDir.cpp
			ApfsLib/ApfsNodeMapper.cpp
			ApfsLib/ApfsNodeMapperBTree.cpp
			ApfsLib/ApfsVolume.cpp
			ApfsLib/BlockDumper.cpp
			ApfsLib/BTree.cpp
			ApfsLib/CheckPointMap.cpp
			ApfsLib/Crc32.cpp
			ApfsLib/Decmpfs.cpp
			ApfsLib/Device.cpp
			ApfsLib/DeviceDMG.cpp
			ApfsLib/DeviceMac.cpp
			ApfsLib/DeviceSparseImage.cpp
			ApfsLib/DiskImageFile.cpp
			ApfsLib/GptPartitionMap.cpp
			ApfsLib/KeyMgmt.cpp
			ApfsLib/PList.cpp
			ApfsLib/Unicode.cpp
			ApfsLib/Util.cpp
			Crypto/Aes.cpp
			Crypto/AesXts.cpp
			Crypto/Asn1Der.cpp
			Crypto/Crypto.cpp
			Crypto/Des.cpp
			Crypto/Sha1.cpp
			Crypto/Sha256.cpp
			Crypto/TripleDes.cpp
		)
		list(TRANSFORM apfs_cpp_sources PREPEND "${APFS_FUSE_SOURCE_DIR}/")
		add_darling_static_library(darling_dmg_apfs FAT SOURCES ${apfs_cpp_sources})
		target_compile_options(darling_dmg_apfs PRIVATE -fvisibility=hidden)
		target_include_directories(darling_dmg_apfs PRIVATE
			"${APFS_FUSE_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/src/external/lzfse/src"
		)
		target_sources(darling-dmg PRIVATE src/APFSReadOnlyVolume.cpp)
		target_compile_definitions(darling-dmg PRIVATE DARLING_DMG_APFS)
		target_include_directories(darling-dmg PRIVATE "${APFS_FUSE_SOURCE_DIR}")
		target_link_libraries(darling-dmg PRIVATE darling_dmg_apfs)
	endif ()
	install(TARGETS darling-dmg DESTINATION libexec/darling/usr/lib/darling)

	# Runs the FUSE file system of an attached image (started by libdarling-dmg).
	add_darling_executable(darling-dmg-mount
		src/main-mount.cpp
		src/FuseWriteMount.cpp
		src/FuseWriteSession.cpp
	)
	target_link_libraries(darling-dmg-mount darling-dmg fuse cxx)
	install(TARGETS darling-dmg-mount DESTINATION libexec/darling/usr/libexec)

	add_darling_executable(hdiutil
		src/main-hdiutil.cpp
	)

	# links the LibreSSL 2.8.3 libcrypto.44 (through libdarling-dmg), so compile against its headers
	target_include_directories(hdiutil BEFORE PRIVATE ${CMAKE_SOURCE_DIR}/src/external/libressl-2.8.3/include)
	target_link_libraries(hdiutil darling-dmg cxx CoreFoundation DiskArbitration)
	install(TARGETS hdiutil DESTINATION libexec/darling/usr/bin)

endif (NOT DARLING)
