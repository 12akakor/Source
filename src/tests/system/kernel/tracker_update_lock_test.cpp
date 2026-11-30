/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <unistd.h>

#include <Application.h>
#include <Window.h>

#include "PoseView.h"
#include "Utilities.h"


using namespace BPrivate;


static PeriodicUpdatePoses*	sPoses;
static BPoseView*			sView;
static BPose*				sPose;
static volatile bool		sViewLocked;
static volatile bool		sPoseRemoved;
static volatile bool		sFinished;


static bool
UpdateCallback(BPose*, void*)
{
	return true;
}


// Stands in for the window thread during an unmount: hold the view lock,
// then take the pose list lock from RemovePose().
static status_t
ViewThread(void*)
{
	if (!sView->LockLooper())
		return B_ERROR;

	sViewLocked = true;
	void* cookie = NULL;
	sPoseRemoved = sPoses->RemovePose(sPose, &cookie);
	sView->UnlockLooper();
	return B_OK;
}


static status_t
Watchdog(void*)
{
	snooze(15000000);
	if (!sFinished) {
		printf("tracker_update_lock_test: FAIL (deadlock)\n");
		_exit(1);
	}
	return B_OK;
}


int
main()
{
	BApplication app("application/x-vnd.r5-tracker-update-lock-test");

	BWindow* window = new BWindow(BRect(0, 0, 200, 200), "test",
		B_TITLED_WINDOW, 0);
	sView = new BPoseView(NULL, 0);
	window->AddChild(sView);
	window->Show();

	PeriodicUpdatePoses poses;
	sPoses = &poses;
	sPose = (BPose*)0x1;	// never dereferenced: the pose is removed first
	poses.AddPose(sPose, sView, UpdateCallback, NULL);

	thread_id watchdog = spawn_thread(Watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL);
	resume_thread(watchdog);
	thread_id viewThread = spawn_thread(ViewThread, "view thread",
		B_NORMAL_PRIORITY, NULL);
	resume_thread(viewThread);

	int32 tries = 0;
	while (!sViewLocked && tries++ < 10000)
		snooze(1000);

	if (!sViewLocked) {
		printf("tracker_update_lock_test: FAIL (view looper did not start)\n");
		return 1;
	}

	poses.DoPeriodicUpdate(false);

	status_t status = B_ERROR;
	wait_for_thread(viewThread, &status);
	sFinished = true;

	bool ok = sViewLocked && sPoseRemoved && status == B_OK;
	printf("tracker_update_lock_test: %s (view lock %s, pose removed %s)\n",
		ok ? "PASS" : "FAIL", sViewLocked ? "ok" : "missing",
		sPoseRemoved ? "yes" : "no");
	return ok ? 0 : 1;
}
