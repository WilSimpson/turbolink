#include "TurboLinkGrpcStatusDetails.h"

namespace
{
	// Protobuf wire types.
	enum : uint32
	{
		WireVarint = 0,
		WireFixed64 = 1,
		WireLengthDelimited = 2,
		WireFixed32 = 5,
	};

	// A read-only view on a byte range. Every read checks the bounds; a failed read leaves the
	// reader unusable (bFailed), so callers can check once at the end of a message.
	struct FWireReader
	{
		const uint8* Cur;
		const uint8* End;
		bool bFailed = false;

		FWireReader(const uint8* Data, size_t Size) : Cur(Data), End(Data + Size) {}

		bool AtEnd() const { return bFailed || Cur >= End; }

		bool ReadVarint(uint64& Out)
		{
			Out = 0;
			for (int32 Shift = 0; Shift < 64; Shift += 7)
			{
				if (Cur >= End)
				{
					bFailed = true;
					return false;
				}
				const uint8 Byte = *Cur++;
				Out |= (uint64)(Byte & 0x7F) << Shift;
				if ((Byte & 0x80) == 0)
				{
					return true;
				}
			}
			// More than 10 bytes: not a varint.
			bFailed = true;
			return false;
		}

		bool ReadTag(uint32& OutField, uint32& OutWireType)
		{
			uint64 Tag;
			if (!ReadVarint(Tag))
			{
				return false;
			}
			OutField = (uint32)(Tag >> 3);
			OutWireType = (uint32)(Tag & 0x7);
			if (OutField == 0)
			{
				bFailed = true;
				return false;
			}
			return true;
		}

		// A length-delimited field as a sub-range of this reader.
		bool ReadBytes(const uint8*& OutData, size_t& OutSize)
		{
			uint64 Length;
			if (!ReadVarint(Length))
			{
				return false;
			}
			if (Length > (uint64)(End - Cur))
			{
				bFailed = true;
				return false;
			}
			OutData = Cur;
			OutSize = (size_t)Length;
			Cur += Length;
			return true;
		}

		bool Skip(uint32 WireType)
		{
			switch (WireType)
			{
			case WireVarint:
			{
				uint64 Ignored;
				return ReadVarint(Ignored);
			}
			case WireFixed64:
				if ((End - Cur) < 8) { bFailed = true; return false; }
				Cur += 8;
				return true;
			case WireLengthDelimited:
			{
				const uint8* Data;
				size_t Size;
				return ReadBytes(Data, Size);
			}
			case WireFixed32:
				if ((End - Cur) < 4) { bFailed = true; return false; }
				Cur += 4;
				return true;
			default:
				// Groups (3, 4) are not used by these messages.
				bFailed = true;
				return false;
			}
		}
	};

	FString ToFString(const uint8* Data, size_t Size)
	{
		if (Size == 0)
		{
			return FString();
		}
		const FUTF8ToTCHAR Converted((const ANSICHAR*)Data, (int32)Size);
		return FString::ConstructFromPtrSize(Converted.Get(), Converted.Length());
	}

	bool TypeUrlIs(const uint8* Url, size_t UrlSize, const char* TypeName)
	{
		// "type.googleapis.com/google.rpc.ErrorInfo": compare what follows the last '/'.
		const size_t NameSize = FCStringAnsi::Strlen(TypeName);
		if (UrlSize < NameSize)
		{
			return false;
		}
		const uint8* Tail = Url + (UrlSize - NameSize);
		if (FMemory::Memcmp(Tail, TypeName, NameSize) != 0)
		{
			return false;
		}
		return UrlSize == NameSize || *(Tail - 1) == '/';
	}

	// map<string, string> entry: 1 = key, 2 = value.
	bool ParseMapEntry(const uint8* Data, size_t Size, FString& OutKey, FString& OutValue)
	{
		FWireReader Reader(Data, Size);
		while (!Reader.AtEnd())
		{
			uint32 Field, WireType;
			if (!Reader.ReadTag(Field, WireType))
			{
				return false;
			}
			if ((Field == 1 || Field == 2) && WireType == WireLengthDelimited)
			{
				const uint8* Bytes;
				size_t BytesSize;
				if (!Reader.ReadBytes(Bytes, BytesSize))
				{
					return false;
				}
				(Field == 1 ? OutKey : OutValue) = ToFString(Bytes, BytesSize);
			}
			else if (!Reader.Skip(WireType))
			{
				return false;
			}
		}
		return !Reader.bFailed;
	}

	// google.rpc.ErrorInfo: 1 = reason, 2 = domain, 3 = metadata (map<string, string>).
	bool ParseErrorInfo(const uint8* Data, size_t Size, FGrpcResult& Out)
	{
		FString Reason, Domain;
		TMap<FString, FString> Metadata;

		FWireReader Reader(Data, Size);
		while (!Reader.AtEnd())
		{
			uint32 Field, WireType;
			if (!Reader.ReadTag(Field, WireType))
			{
				return false;
			}
			if (Field >= 1 && Field <= 3 && WireType == WireLengthDelimited)
			{
				const uint8* Bytes;
				size_t BytesSize;
				if (!Reader.ReadBytes(Bytes, BytesSize))
				{
					return false;
				}
				if (Field == 1)
				{
					Reason = ToFString(Bytes, BytesSize);
				}
				else if (Field == 2)
				{
					Domain = ToFString(Bytes, BytesSize);
				}
				else
				{
					FString Key, Value;
					if (!ParseMapEntry(Bytes, BytesSize, Key, Value))
					{
						return false;
					}
					Metadata.Add(MoveTemp(Key), MoveTemp(Value));
				}
			}
			else if (!Reader.Skip(WireType))
			{
				return false;
			}
		}
		if (Reader.bFailed)
		{
			return false;
		}

		Out.Reason = MoveTemp(Reason);
		Out.Domain = MoveTemp(Domain);
		Out.Metadata = MoveTemp(Metadata);
		return true;
	}

	// google.protobuf.Duration: 1 = seconds (int64), 2 = nanos (int32).
	bool ParseDuration(const uint8* Data, size_t Size, double& OutSeconds)
	{
		int64 Seconds = 0;
		int32 Nanos = 0;

		FWireReader Reader(Data, Size);
		while (!Reader.AtEnd())
		{
			uint32 Field, WireType;
			if (!Reader.ReadTag(Field, WireType))
			{
				return false;
			}
			if ((Field == 1 || Field == 2) && WireType == WireVarint)
			{
				uint64 Value;
				if (!Reader.ReadVarint(Value))
				{
					return false;
				}
				if (Field == 1)
				{
					Seconds = (int64)Value;
				}
				else
				{
					Nanos = (int32)(int64)Value;
				}
			}
			else if (!Reader.Skip(WireType))
			{
				return false;
			}
		}
		if (Reader.bFailed)
		{
			return false;
		}
		OutSeconds = (double)Seconds + (double)Nanos / 1e9;
		return true;
	}

	// google.rpc.RetryInfo: 1 = retry_delay (Duration).
	bool ParseRetryInfo(const uint8* Data, size_t Size, FGrpcResult& Out)
	{
		FWireReader Reader(Data, Size);
		while (!Reader.AtEnd())
		{
			uint32 Field, WireType;
			if (!Reader.ReadTag(Field, WireType))
			{
				return false;
			}
			if (Field == 1 && WireType == WireLengthDelimited)
			{
				const uint8* Bytes;
				size_t BytesSize;
				double Seconds = 0.0;
				if (!Reader.ReadBytes(Bytes, BytesSize) || !ParseDuration(Bytes, BytesSize, Seconds))
				{
					return false;
				}
				// A day is far beyond any real retry delay; the clamp keeps a hostile value harmless.
				Out.RetryAfterSeconds = (float)FMath::Clamp(Seconds, 0.0, 86400.0);
			}
			else if (!Reader.Skip(WireType))
			{
				return false;
			}
		}
		return !Reader.bFailed;
	}

	// google.protobuf.Any: 1 = type_url, 2 = value.
	bool ParseAny(const uint8* Data, size_t Size, FGrpcResult& Out, bool& bHaveErrorInfo, bool& bHaveRetryInfo)
	{
		const uint8* Url = nullptr;
		size_t UrlSize = 0;
		const uint8* Value = nullptr;
		size_t ValueSize = 0;

		FWireReader Reader(Data, Size);
		while (!Reader.AtEnd())
		{
			uint32 Field, WireType;
			if (!Reader.ReadTag(Field, WireType))
			{
				return false;
			}
			if ((Field == 1 || Field == 2) && WireType == WireLengthDelimited)
			{
				const uint8* Bytes;
				size_t BytesSize;
				if (!Reader.ReadBytes(Bytes, BytesSize))
				{
					return false;
				}
				if (Field == 1)
				{
					Url = Bytes;
					UrlSize = BytesSize;
				}
				else
				{
					Value = Bytes;
					ValueSize = BytesSize;
				}
			}
			else if (!Reader.Skip(WireType))
			{
				return false;
			}
		}
		if (Reader.bFailed || Url == nullptr)
		{
			return !Reader.bFailed;
		}

		// An Any without a value is an empty message.
		static const uint8 Empty = 0;
		if (Value == nullptr)
		{
			Value = &Empty;
			ValueSize = 0;
		}

		if (!bHaveErrorInfo && TypeUrlIs(Url, UrlSize, "google.rpc.ErrorInfo"))
		{
			bHaveErrorInfo = ParseErrorInfo(Value, ValueSize, Out);
			return bHaveErrorInfo;
		}
		if (!bHaveRetryInfo && TypeUrlIs(Url, UrlSize, "google.rpc.RetryInfo"))
		{
			bHaveRetryInfo = ParseRetryInfo(Value, ValueSize, Out);
			return bHaveRetryInfo;
		}
		return true;
	}
}

bool TurboLinkStatusDetails::Parse(const uint8* Data, size_t Size, FGrpcResult& OutResult)
{
	if (Data == nullptr || Size == 0)
	{
		return true;
	}

	// google.rpc.Status: 1 = code, 2 = message, 3 = details (repeated Any).
	bool bHaveErrorInfo = false;
	bool bHaveRetryInfo = false;
	bool bAllParsed = true;

	FWireReader Reader(Data, Size);
	while (!Reader.AtEnd())
	{
		uint32 Field, WireType;
		if (!Reader.ReadTag(Field, WireType))
		{
			return false;
		}
		if (Field == 3 && WireType == WireLengthDelimited)
		{
			const uint8* Bytes;
			size_t BytesSize;
			if (!Reader.ReadBytes(Bytes, BytesSize))
			{
				return false;
			}
			// One bad detail does not hide the others.
			bAllParsed &= ParseAny(Bytes, BytesSize, OutResult, bHaveErrorInfo, bHaveRetryInfo);
		}
		else if (!Reader.Skip(WireType))
		{
			return false;
		}
	}
	return bAllParsed && !Reader.bFailed;
}
