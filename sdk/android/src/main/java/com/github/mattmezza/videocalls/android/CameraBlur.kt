package com.github.mattmezza.videocalls.android

/** The background blur applied to the local camera preview and outgoing camera track. */
enum class CameraBlur { OFF, STANDARD, PORTRAIT }

/** The state of the requested [CameraBlur]. */
enum class CameraBlurStatus { OFF, PENDING, ACTIVE, UNAVAILABLE }
