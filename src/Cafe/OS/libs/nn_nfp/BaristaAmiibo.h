#pragma once

namespace PhysicalAmiibo
{
	// Called on the emulation thread while the title is running.
	void Update(uint64 detectionId);
	void RequestScan(uint64 detectionId);
	// Called after the title's scheduler has stopped.
	void Reset();
}
