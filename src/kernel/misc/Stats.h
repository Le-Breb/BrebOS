#pragma once

class Stats
{
public:
    // Periodically sends snapshots of the kernel state to the host. Entry point of a kernel process
    [[noreturn]]
    static void run();
};
