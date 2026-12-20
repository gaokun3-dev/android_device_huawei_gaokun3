// SPDX-License-Identifier: Apache-2.0
///////////////////////////////////////////////////////////////////////////////
// THIS FILE IS IMMUTABLE. DO NOT EDIT IN ANY CASE.                          //
///////////////////////////////////////////////////////////////////////////////

// This file is a snapshot of an AIDL file. Do not edit it manually. There are
// two cases:
// 1). this is a frozen version file - do not edit this in any case.
// 2). this is a 'current' file. If you make a backwards compatible change to
//     the interface (from the latest frozen version), the build system will
//     prompt you to update this file with `m <name>-update-api`.
//
// You must not make a backward incompatible change to any AIDL file built
// with the aidl_interface module type with versions property set. The module
// type is used to build AIDL files in a way that they can be used across
// independently updatable components of the system. If a device is shipped
// with such a backward incompatible change, it has a high risk of breaking
// later when a module using the interface is updated, e.g., Mainline modules.

package vendor.gaokun3.facesense;
@VintfStability
parcelable FaceSenseResult {
  int status = STATUS_UNAVAILABLE /* 2 */;
  boolean detected = false;
  int rotationDegrees = 0;
  float score = 0.0f;
  float eyeDistanceRatio = 0.0f;
  float yaw = 0.0f;
  float pitch = 0.0f;
  float roll = 0.0f;
  float brightness = 0.0f;
  const int STATUS_OK = 0;
  const int STATUS_BUSY = 1;
  const int STATUS_UNAVAILABLE = 2;
  const int STATUS_INVALID_ARG = 3;
}
