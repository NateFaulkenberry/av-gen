# ADR-3523: a resumed job always wakes

Status: accepted

`JobSystem::resume` cleared the pause flag without the job's mutex. The job's wait looks at the flag and then sleeps, under that
mutex. If the flag changed and the wake came between the two, the job slept on with nobody left to wake it. The destructor had
the same gap, and then waited for that job.

Both now change the flags under the job's mutex. `cancel` already took it before its wake.

No part of the program resumes a job through this path today, so nobody has met it.
