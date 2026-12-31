#import <Foundation/Foundation.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES2/gl.h>
#import <OpenGLES/ES2/glext.h>
#import <cstdio>
#import <cstdint>

int main() {
    @autoreleasepool {
        EAGLContext *ctx = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES2];
        [EAGLContext setCurrentContext:ctx];

        GLuint fbo, rt, srcTex;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glGenTextures(1, &rt);
        glBindTexture(GL_TEXTURE_2D, rt);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);

        // Source texture filled with (40, 200, 100, 255)
        uint8_t srcPx[4 * 4 * 4];
        for (int i = 0; i < 16; i++) { srcPx[i*4+0]=40; srcPx[i*4+1]=200; srcPx[i*4+2]=100; srcPx[i*4+3]=255; }
        glGenTextures(1, &srcTex);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, srcTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, srcPx);

        const char *vs =
            "attribute vec4 a_pos;\n"
            "attribute vec2 a_uv;\n"
            "varying vec2 v_uv;\n"
            "void main() { v_uv = a_uv; gl_Position = a_pos; }\n";
        const char *fs =
            "precision mediump float;\n"
            "varying vec2 v_uv;\n"
            "uniform sampler2D u_tex;\n"
            "uniform vec4 u_scale;\n"
            "void main() { gl_FragColor = texture2D(u_tex, v_uv) * u_scale; }\n";

        GLuint v = glCreateShader(GL_VERTEX_SHADER); glShaderSource(v, 1, &vs, nullptr); glCompileShader(v);
        GLuint f = glCreateShader(GL_FRAGMENT_SHADER); glShaderSource(f, 1, &fs, nullptr); glCompileShader(f);
        GLuint prog = glCreateProgram(); glAttachShader(prog, v); glAttachShader(prog, f); glLinkProgram(prog);
        glUseProgram(prog);

        glViewport(0, 0, 64, 64);
        glClearColor(0.0, 0.0, 0.0, 1.0);
        glClear(GL_COLOR_BUFFER_BIT);

        float verts[] = { -1,-1, 0,0,  1,-1, 1,0,  -1,1, 0,1,  1,1, 1,1 };
        GLint pLoc = glGetAttribLocation(prog, "a_pos");
        GLint uLoc = glGetAttribLocation(prog, "a_uv");
        glEnableVertexAttribArray(pLoc);
        glEnableVertexAttribArray(uLoc);
        glVertexAttribPointer(pLoc, 2, GL_FLOAT, GL_FALSE, 16, verts);
        glVertexAttribPointer(uLoc, 2, GL_FLOAT, GL_FALSE, 16, verts + 2);
        glUniform1i(glGetUniformLocation(prog, "u_tex"), 0);
        glUniform4f(glGetUniformLocation(prog, "u_scale"), 2.0f, 0.5f, 1.5f, 1.0f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glFinish();

        uint8_t px[4] = {0};
        glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        // Expect (40*2=80, 200*0.5=100, 100*1.5=150, 255)
        fprintf(stderr, "[UNHOOKED GLES2+TEX+UNIFORM] pixel=(%u, %u, %u, %u) expect=(80, 100, 150, 255) glErr=0x%x\n",
                px[0], px[1], px[2], px[3], glGetError());
    }
    return 0;
}
