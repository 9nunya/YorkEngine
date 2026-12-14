// 64-bit totals in the report (after the kernel has declared `report`).

// A 64-bit total in two words: low then high.
void addWide(uint lo, uint value) {
    if (value == 0u)
        return;
    uint old = atomicAdd(report[lo], value);
    if (old + value < old)
        atomicAdd(report[lo + 1u], 1u);
}
