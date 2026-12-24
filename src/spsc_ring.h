#pragma once

#include <atomic>
#include <cstddef>

// Fixed-size queue for exactly one producer thread and one consumer thread, with no locks and no
// allocation. The game thread pushes one record per frame; the collector thread pops them.
// A push onto a full queue fails (and is counted by the caller) instead of blocking the game.
template <typename T, size_t Capacity>
class SpscRing
{
	static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");

public:
	bool Push(const T& value)
	{
		const size_t head = m_head.load(std::memory_order_relaxed);
		const size_t tail = m_tail.load(std::memory_order_acquire);
		if (head - tail >= Capacity)
		{
			return false;
		}
		m_items[head & (Capacity - 1)] = value;
		m_head.store(head + 1, std::memory_order_release);
		return true;
	}

	bool Pop(T& value)
	{
		const size_t tail = m_tail.load(std::memory_order_relaxed);
		const size_t head = m_head.load(std::memory_order_acquire);
		if (tail == head)
		{
			return false;
		}
		value = m_items[tail & (Capacity - 1)];
		m_tail.store(tail + 1, std::memory_order_release);
		return true;
	}

private:
	T m_items[Capacity];
	alignas(64) std::atomic<size_t> m_head{ 0 };
	alignas(64) std::atomic<size_t> m_tail{ 0 };
};
