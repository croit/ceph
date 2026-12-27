# unittest_mds_authcap
add_executable(unittest_mds_authcap
  TestMDSAuthCaps.cc
  $<TARGET_OBJECTS:unit-main>
  )
add_ceph_unittest(unittest_mds_authcap)
target_link_libraries(unittest_mds_authcap mds global ${BLKID_LIBRARIES})

# unittest_mds_sessionfilter
add_executable(unittest_mds_sessionfilter
  TestSessionFilter.cc
  $<TARGET_OBJECTS:unit-main>
  )
add_ceph_unittest(unittest_mds_sessionfilter)
target_link_libraries(unittest_mds_sessionfilter mds osdc ceph-common global ${BLKID_LIBRARIES})

# unittest_mds_capability
add_executable(unittest_mds_capability
  TestCapability.cc
  $<TARGET_OBJECTS:unit-main>
  )
add_ceph_unittest(unittest_mds_capability)
target_link_libraries(unittest_mds_capability mds osdc ceph-common global ${BLKID_LIBRARIES})

# unittest_mds_cap_ack_expediter
add_executable(unittest_mds_cap_ack_expediter
  TestCapAckExpediter.cc
  $<TARGET_OBJECTS:unit-main>
  )
add_ceph_unittest(unittest_mds_cap_ack_expediter)
target_link_libraries(unittest_mds_cap_ack_expediter mds global ${BLKID_LIBRARIES})

# unittest_mds_cap_ack_order
add_executable(unittest_mds_cap_ack_order
  TestCapAckOrder.cc
  $<TARGET_OBJECTS:unit-main>
  )
add_ceph_unittest(unittest_mds_cap_ack_order)
target_link_libraries(unittest_mds_cap_ack_order mds global ${BLKID_LIBRARIES})
