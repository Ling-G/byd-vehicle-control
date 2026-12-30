#pragma once

typedef enum {
    VEHICLE_OP_IDLE,
    VEHICLE_OP_CONTROL,
    VEHICLE_OP_OTA,
    VEHICLE_OP_LEGACY,
    VEHICLE_OP_WIFI,
    VEHICLE_OP_PAIRING,
    VEHICLE_OP_MICRO,
    VEHICLE_OP_MICRO_DIAG,
} vehicle_operation_t;

// Returns IDLE on success, or the current owner. The owner may hand off to another task.
vehicle_operation_t vehicle_operation_try_acquire(vehicle_operation_t operation);
vehicle_operation_t vehicle_operation_current(void);
void vehicle_operation_release(vehicle_operation_t operation);
