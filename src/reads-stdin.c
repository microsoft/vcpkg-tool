#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <Windows.h>

static int check_output_pipe_state(DWORD std_handle)
{
    HANDLE h = GetStdHandle(std_handle);
    DWORD state = 0;
    DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
    if (h == INVALID_HANDLE_VALUE || h == NULL)
    {
        return 10;
    }
    if (GetFileType(h) != FILE_TYPE_PIPE)
    {
        return 11;
    }
    if (!GetNamedPipeHandleStateW(h, &state, NULL, NULL, NULL, NULL, 0))
    {
        return 12;
    }
    if (!SetNamedPipeHandleState(h, &mode, NULL, NULL))
    {
        return 13;
    }
    mode = PIPE_READMODE_BYTE | PIPE_WAIT;
    if (!SetNamedPipeHandleState(h, &mode, NULL, NULL))
    {
        return 14;
    }
    return 0;
}
#else // ^^^ _WIN32 / !_WIN32 vvv
#include <fcntl.h>
#include <unistd.h>

static int check_output_pipe_state(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    if (flags == -1)
    {
        return 10;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1)
    {
        return 11;
    }
    if (fcntl(fd, F_SETFL, flags) == -1)
    {
        return 12;
    }
    return 0;
}
#endif // ^^^ !_WIN32

// This program reads stdin and asserts that it is the expected value repeated
// until stdin ends

int main(int argc, char** argv)
{
    if (argc > 1 && strcmp(argv[1], "--check-pipe-state") == 0)
    {
#if defined(_WIN32)
        int rc = check_output_pipe_state(STD_OUTPUT_HANDLE);
        if (rc != 0)
        {
            return rc;
        }
        rc = check_output_pipe_state(STD_ERROR_HANDLE);
        if (rc != 0)
        {
            return rc;
        }
#else  // ^^^ _WIN32 / !_WIN32 vvv
        int rc = check_output_pipe_state(STDOUT_FILENO);
        if (rc != 0)
        {
            return rc;
        }
        rc = check_output_pipe_state(STDERR_FILENO);
        if (rc != 0)
        {
            return rc;
        }
#endif // ^^^ !_WIN32
        puts("success");
        return 0;
    }

    char buffer[20];
    // The repeated string 'example' is intentionally a prime length to make hitting buffering edge
    // cases more likely
    const char expected[] = "exampleexampleexampleexamp";
    size_t offset = 0; // always between 0 and 6
    for (;;)
    {
        size_t read_amount = fread(buffer, 1, sizeof(buffer), stdin);
        if (argc > 1)
        {
            puts(argv[1]);
            fflush(stdout);
        }
        if (read_amount == 0)
        {
            if (feof(stdin))
            {
                puts("success");
                return 0;
            }
            return 1;
        }

        if (memcmp(buffer, expected + offset, read_amount) != 0)
        {
            return 2;
        }
        offset = (offset + read_amount) % 7;
    }
}
