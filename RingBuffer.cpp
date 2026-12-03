#include "RingBuffer.h"

#include <cstring>

int RingBuffer::GetUsedSize()
{
	return (tail_ - head_ + BUFFER_SIZE) % BUFFER_SIZE;
}

int RingBuffer::GetEmptySize()
{
	return BUFFER_SIZE - GetUsedSize() - 1;
}

int RingBuffer::GetLinearUsedSize()
{
	if (tail_ == head_)
		return 0;
	if (head_ < tail_)
		return tail_ - head_;
	return BUFFER_SIZE - head_;
}

// One slot stays empty so "full" and "empty" differ (tail_ == head_ means empty).
// That slot only matters when tail_ would wrap onto head_, i.e. when head_ == 0.
// Always subtracting 1 here made tail_ stop at BUFFER_SIZE-1; once the buffer was
// drained there (head_ == tail_ == 4095) this returned 0, PostRecv skipped WSARecv,
// and the session never received again (~4KB of client input, found by the k6 load test).
int RingBuffer::GetLinearEmptySize()
{
	if (tail_ >= head_)
		return BUFFER_SIZE - tail_ - (head_ == 0 ? 1 : 0);
	return head_ - tail_ - 1;
}

char* RingBuffer::GetHead()
{
	return &buffer_[head_];
}

char* RingBuffer::GetTail()
{
	return &buffer_[tail_];
}

void RingBuffer::moveHead(int bytes)
{
	head_ = (head_ + bytes) % BUFFER_SIZE;
}

void RingBuffer::moveTail(int bytes)
{
	tail_ = (tail_ + bytes) % BUFFER_SIZE;
}

void RingBuffer::Peek(char* dest, int len)
{
	if (GetUsedSize() < len) return;
	if (tail_ >= head_)
	{
		memcpy(dest, &buffer_[head_], len);
	} else
	{
		int rightSize = BUFFER_SIZE - head_;
		if (len <= rightSize)
		{
			memcpy(dest, &buffer_[head_], len);
		} else
		{
			memcpy(dest, &buffer_[head_], rightSize);
			memcpy(dest + rightSize, &buffer_[0], len - rightSize);
		}
	}
}

bool RingBuffer::Write(const char* data, int len)
{
	if (len > GetEmptySize()) return false;

	int rightSize = BUFFER_SIZE - tail_;
	if (len <= rightSize)
	{
		memcpy(&buffer_[tail_], data, len);
	} else
	{
		memcpy(&buffer_[tail_], data, rightSize);
		memcpy(&buffer_[0], data + rightSize, len - rightSize);
	}

	return true;
}

void RingBuffer::Clear()
{
	head_ = tail_ = 0;
}
