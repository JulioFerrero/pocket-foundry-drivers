/* Translates one desktop GLSL file as LTW's glShaderSource does, into <out>. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_GEOMETRY_SHADER 0x8DD9
#define GL_COMPUTE_SHADER 0x91B9

char *optimize_shader(char *source, unsigned type, int vGLSLVersion, int vTargetGLSLVersion);

int main(int argc, char **argv)
{
    if (argc != 4) { fprintf(stderr, "usage: harness <vert|frag|geom|comp> <file> <out>\n"); return 2; }
    unsigned type = !strcmp(argv[1], "vert") ? GL_VERTEX_SHADER : !strcmp(argv[1], "frag") ? GL_FRAGMENT_SHADER :
                    !strcmp(argv[1], "geom") ? GL_GEOMETRY_SHADER : GL_COMPUTE_SHADER;
    FILE *f = fopen(argv[2], "rb");
    if (!f) { perror(argv[2]); return 2; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *source = malloc(size + 1);
    if (fread(source, 1, size, f) != (size_t)size) return 2;
    source[size] = 0;
    fclose(f);
    char *out = optimize_shader(source, type, 460, 320);
    if (!out) { fprintf(stderr, "LTW returned nothing\n"); return 1; }
    FILE *o = fopen(argv[3], "wb");
    if (!o) { perror(argv[3]); return 2; }
    fputs(out, o);
    fclose(o);
    return 0;
}
