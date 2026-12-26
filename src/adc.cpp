#include <stdint.h>
#include <cstring>
#include "adc.h"

enum
{
	ADC_PLAIN = 1,
	ADC_2BYTE,
	ADC_3BYTE
};


/* Compression phrases
 * store phrase - 1 byte header + data, first byte 0x80-0xFF, max length 0x80 (7 bits + 1), no offset
 * short phrase - 2 byte header + data, first byte 0x00-0x3F, max length 0x12 (4 bits + 3), max offset 0x3FF (10 bits)
 * long phrase  - 3 byte header + data, first byte 0x40-0x7F, max length 0x43 (6 bits + 4), max offset 0xFFFF (16 bits)
 */

int adc_decompress(int in_size, uint8_t* input, int avail_size, uint8_t* output, int restartIndex, int* bytes_written)
{
	if (in_size < 0 || avail_size < 0 || restartIndex < 0 || restartIndex > avail_size ||
			bytes_written == nullptr || (in_size && input == nullptr) || (avail_size && output == nullptr))
		return -1;

	int inputPosition = 0;
	int outputPosition = restartIndex;
	while (inputPosition < in_size)
	{
		const uint8_t command = input[inputPosition];
		const int chunk_type = adc_chunk_type(command);
		const int chunk_size = adc_chunk_size(command);
		if (chunk_type == ADC_PLAIN)
		{
			if (chunk_size + 1 > in_size - inputPosition || chunk_size > avail_size - outputPosition)
				break;
			memcpy(output + outputPosition, input + inputPosition + 1, chunk_size);
			inputPosition += chunk_size + 1;
			outputPosition += chunk_size;
			continue;
		}

		const int headerSize = chunk_type == ADC_2BYTE ? 2 : 3;
		if (headerSize > in_size - inputPosition)
			break;
		const int offset = adc_chunk_offset(input + inputPosition);
		if (offset >= outputPosition)
			return -1;
		if (chunk_size > avail_size - outputPosition)
			break;
		for (int copied = 0; copied < chunk_size; ++copied)
		{
			output[outputPosition] = output[outputPosition - offset - 1];
			++outputPosition;
		}
		inputPosition += headerSize;
	}
	*bytes_written = outputPosition;
	return inputPosition;
}

int adc_chunk_type(char _byte)
{
	if (_byte & 0x80)
		return ADC_PLAIN;
	else if (_byte & 0x40)
		return ADC_3BYTE;
	else
		return ADC_2BYTE;
}

int adc_chunk_size(char _byte)
{
	switch (adc_chunk_type(_byte))
	{
	case ADC_PLAIN:
		return (_byte & 0x7F) + 1;
	case ADC_2BYTE:
		return ((_byte & 0x3F) >> 2) + 3;
	case ADC_3BYTE:
		return (_byte & 0x3F) + 4;
	}
	return -1;
}

int adc_chunk_offset(unsigned char *chunk_start)
{
	switch (adc_chunk_type(*chunk_start))
	{
	case ADC_PLAIN:
		return 0;
	case ADC_2BYTE:
		return ((((unsigned char)*chunk_start & 0x03)) << 8) + (unsigned char)*(chunk_start + 1);
	case ADC_3BYTE:
		return (((unsigned char)*(chunk_start + 1)) << 8) + (unsigned char)*(chunk_start + 2);
	}
	return -1;
}
