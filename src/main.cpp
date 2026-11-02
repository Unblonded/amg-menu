#include "app/App.h"
#include "ui/Theme.h"

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"

#include <GLFW/glfw3.h>
#include <cstdio>

static void glfwError(int e, const char* desc) {
    std::fprintf(stderr, "GLFW error %d: %s\n", e, desc);
}

int main() {
    glfwSetErrorCallback(glfwError);
    if (!glfwInit()) { std::fprintf(stderr, "glfwInit failed\n"); return 1; }

    // GL 3.2 core — fine for ImGui on macOS/Linux/Windows.
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#ifdef __APPLE__
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
#endif
    glfwWindowHint(GLFW_SCALE_TO_MONITOR, GLFW_TRUE);

    GLFWwindow* win = glfwCreateWindow(1320, 860, "amg-menu - IC204 backup & probe", nullptr, nullptr);
    if (!win) { std::fprintf(stderr, "window creation failed\n"); glfwTerminate(); return 1; }
    glfwMakeContextCurrent(win);
    glfwSwapInterval(1); // vsync

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // don't litter an imgui.ini next to the binary
    theme::apply();
    theme::loadMonoFont(io);  // SF Mono / Menlo / DejaVu; the UI default
    theme::loadBadgeFont(io); // embedded badge face for the AMG wordmark / title
    io.FontGlobalScale = 0.5f; // both are rasterised at 2x for Retina

    ImGui_ImplGlfw_InitForOpenGL(win, true);
    ImGui_ImplOpenGL3_Init("#version 150");

    App app;

    while (true) {
        if (glfwWindowShouldClose(win)) {
            if (app.mayClose()) break;
            glfwSetWindowShouldClose(win, GLFW_FALSE);
        }
        glfwPollEvents();
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        app.draw();

        ImGui::Render();
        int w, h; glfwGetFramebufferSize(win, &w, &h);
        glViewport(0, 0, w, h);
        glClearColor(0.086f, 0.090f, 0.106f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(win);
    }

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(win);
    glfwTerminate();
    return 0;
}
